/** @file
  DBY-W09 volume browser and EFI launcher.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>

#include <Guid/FileInfo.h>
#include <Guid/EventGroup.h>
#include <Pi/PiFirmwareFile.h>
#include <Pi/PiFirmwareVolume.h>   /* EFI_FV_FILE_ATTRIBUTES —— FirmwareVolume2.h 依赖它 */

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>          /* MmioRead32 / MmioWrite32 —— 时钟探针用 */
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>   /* gRT —— 读 DbySdDiag 变量要用 */

#include <Protocol/DevicePath.h>
#include <Protocol/DriverBinding.h>            /* EFI_DRIVER_BINDING_PROTOCOL */
#include <Protocol/PciIo.h>                 /* EFI_PCI_IO_PROTOCOL / EFI_PCI_DEVICE_ENABLE */
#include <Protocol/SdMmcOverride.h>             /* EDKII_SD_MMC_OVERRIDE */
#include <Protocol/BlockIo.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileSystemInfo.h>    /* EFI_FILE_SYSTEM_INFO / SIZE_OF_EFI_FILE_SYSTEM_INFO */
#include <Protocol/EfiKeypadDevice.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextOut.h>
#include <Protocol/DevicePathToText.h>
#include <Protocol/BlockIo.h>
#include <Protocol/SdMmcOverride.h>            /* gEdkiiSdMmcOverrideProtocolGuid */
#include <Protocol/NonDiscoverableDevice.h>    /* gEdkiiNonDiscoverableDeviceProtocolGuid */
#include <Protocol/SdMmcPassThru.h>            /* gEfiSdMmcPassThruProtocolGuid */
#include <Guid/GlobalVariable.h>
#include <Guid/NonDiscoverableDevice.h>       /* gEdkiiNonDiscoverableSdhciDeviceGuid */
#include <Protocol/Cpu.h>                     /* gEfiCpuArchProtocolGuid */

/* ---------------- 硬上限 ---------------- */
#define MAX_ITEMS        24
#define MAX_PATH_LEN     512
#define BROWSER_BATCH    (MAX_ITEMS - 3)
#define MAX_SCAN_DEPTH   3
#define MAX_DIR_ENTRIES  256
#define KEY_TIMEOUT_SEC  60
#define POLL_STALL_US    50000      /* 50 ms */
#define DIR_BUF_SIZE     (4 * 1024)
#define UI_MENU_ROWS     3
#define UI_LOG_LINES     18
#define DBY_LOG_SCAN_CODE 0x000C  /* UEFI SCAN_F2 */

#define DBY_PHYFB_SIGNATURE  0x46504244u
#define DBY_PHYFB_VERSION    1
typedef struct {
  UINT32  Signature;
  UINT32  Version;
  UINT64  PhysBase;
  UINT32  PanelW;
  UINT32  PanelH;
  UINT32  PitchBytes;
  UINT32  Rotation;
  UINT32  LogicalW;
  UINT32  LogicalH;
  EFI_STATUS (EFIAPI *SetPhysicalMode)(BOOLEAN Enable);
} DBY_PHYFB_INFO;

STATIC EFI_GUID gDbyPhyFbInfoProtocolGuid = {
  0x124e37b7, 0xca39, 0x4c80, { 0x90, 0x4d, 0xeb, 0x46, 0xbf, 0x58, 0xec, 0xca }
};




typedef enum {
  MenuEfi, MenuVolume, MenuFolder, MenuFile, MenuUp, MenuNext, MenuPrev, MenuTooLong
} MENU_KIND;

typedef struct {
  MENU_KIND   Kind;
  EFI_HANDLE  FsHandle;
  CHAR16      Path[MAX_PATH_LEN];
  CHAR16      Label[80];
} DBY_BOOT_ITEM;

STATIC DBY_BOOT_ITEM  mItems[MAX_ITEMS];
STATIC UINTN          mItemCount     = 0;
/* 诊断用：本次共扫到多少个 SimpleFileSystem handle / 多少个能 OpenVolume */
STATIC UINTN          mFsHandleCount = 0;
STATIC UINTN          mFsOpenCount   = 0;

STATIC UINTN          mMenuPage      = 0;
STATIC UINTN          mMenuPageCount = 1;

/* 菜单项：mItems[0..mItemCount-1] 是扫到的 EFI；后面是固定项 */
STATIC CONST CHAR16  *mFixedLog    = L"Diagnostics / TF card directory";
STATIC CONST CHAR16  *mFixedExit   = L"Exit (return to firmware)";

//
// Mu 的 BaseLib.h 不导出 StrCpy / StrCat，这里手写，避免依赖不存在的符号。
//
STATIC
VOID
DbyCopyStr (
  OUT CHAR16       *Dest,
  IN  CONST CHAR16 *Src
  )
{
  UINTN  i;

  i = 0;
  do {
    Dest[i] = Src[i];
  } while (Src[i++] != L'\0');
}

STATIC
VOID
DbyCatStr (
  IN OUT CHAR16       *Dest,
  IN     CONST CHAR16 *Src
  )
{
  UINTN  i;

  i = 0;
  while (Dest[i] != L'\0') {
    i++;
  }
  while (Src[0] != L'\0') {
    Dest[i++] = Src[0];
    Src++;
  }
  Dest[i] = L'\0';
}

STATIC CONST CHAR16  mFallbackPath[] = L"\\EFI\\BOOT\\BOOTAA64.EFI";

STATIC
BOOLEAN
IsFallbackPath (CONST CHAR16 *Path)
{
  for (UINTN I = 0; I < ARRAY_SIZE (mFallbackPath); I++) {
    CHAR16 Ch = Path[I];
    if ((Ch >= L'a') && (Ch <= L'z')) {
      Ch -= L'a' - L'A';
    }
    if (Ch != mFallbackPath[I]) {
      return FALSE;
    }
  }
  return TRUE;
}

STATIC
BOOLEAN
IsEfiFileName (
  IN CONST CHAR16  *Name
  )
{
  UINTN  Len;

  if (Name == NULL) {
    return FALSE;
  }

  Len = StrLen (Name);
  if (Len < 5) {
    return FALSE;
  }

  return (BOOLEAN)(
            (Name[Len - 4] == L'.') &&
            ((Name[Len - 3] == L'e') || (Name[Len - 3] == L'E')) &&
            ((Name[Len - 2] == L'f') || (Name[Len - 2] == L'F')) &&
            ((Name[Len - 1] == L'i') || (Name[Len - 1] == L'I'))
            );
}

STATIC
BOOLEAN
IsDotEntry (
  IN CONST CHAR16  *Name
  )
{
  if (Name == NULL) {
    return TRUE;
  }

  if (StrCmp (Name, L".") == 0) {
    return TRUE;
  }

  if (StrCmp (Name, L"..") == 0) {
    return TRUE;
  }

  return FALSE;
}

STATIC
VOID
ScanDirectory (
  IN EFI_HANDLE          FsHandle,
  IN EFI_FILE_PROTOCOL   *Dir,
  IN CONST CHAR16        *Prefix,
  IN UINTN               Depth
  )
{
  EFI_STATUS     Status;
  VOID           *Buf;
  UINTN          BufSize;
  UINTN          Entries;
  EFI_FILE_INFO  *Info;
  UINTN          PrefixLen;

  if ((Dir == NULL) || (Depth > MAX_SCAN_DEPTH) || (mItemCount >= MAX_ITEMS)) {
    return;
  }

  Buf = AllocatePool (DIR_BUF_SIZE);
  if (Buf == NULL) {
    return;
  }

  PrefixLen = StrLen (Prefix);
  Entries   = 0;

  for ( ; Entries < MAX_DIR_ENTRIES; Entries++) {
    BufSize = DIR_BUF_SIZE;
    Status  = Dir->Read (Dir, &BufSize, Buf);
    if (EFI_ERROR (Status) || (BufSize == 0)) {
      break;            /* 读失败或读到头 —— 直接结束，不重试 */
    }

    if (BufSize < SIZE_OF_EFI_FILE_INFO + sizeof (CHAR16) || BufSize > DIR_BUF_SIZE ||
        ((EFI_FILE_INFO *)Buf)->FileName[(BufSize - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16) - 1] != 0) {
      break;
    }
    Info = (EFI_FILE_INFO *)Buf;
    if (IsDotEntry (Info->FileName)) {
      continue;
    }

    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      /* 子目录：递归，但受深度限制 */
      EFI_FILE_PROTOCOL  *Child;
      CHAR16              ChildPath[MAX_PATH_LEN];

      if (Depth + 1 > MAX_SCAN_DEPTH) {
        continue;
      }

      /* 拼接子目录路径，超长就跳过 */
      if (PrefixLen + StrLen (Info->FileName) + 2 >= MAX_PATH_LEN) {
        continue;
      }

      DbyCopyStr (ChildPath, Prefix);
      DbyCatStr  (ChildPath, L"\\");
      DbyCatStr  (ChildPath, Info->FileName);

      Child  = NULL;
      Status = Dir->Open (Dir, &Child, Info->FileName, EFI_FILE_MODE_READ, 0);
      if (!EFI_ERROR (Status) && (Child != NULL)) {
        ScanDirectory (FsHandle, Child, ChildPath, Depth + 1);
        Child->Close (Child);
      }
    } else if (IsEfiFileName (Info->FileName)) {
      /* 命中 EFI 文件 */
      if (mItemCount >= MAX_ITEMS) {
        break;
      }

      if (PrefixLen + StrLen (Info->FileName) + 2 >= MAX_PATH_LEN) {
        continue;
      }

      mItems[mItemCount].Kind = MenuEfi;
      mItems[mItemCount].FsHandle = FsHandle;
      DbyCopyStr (mItems[mItemCount].Path, Prefix);
      DbyCatStr  (mItems[mItemCount].Path, L"\\");
      DbyCatStr  (mItems[mItemCount].Path, Info->FileName);

      if (IsFallbackPath (mItems[mItemCount].Path)) {
        for (UINTN J = mFsOpenCount; J < mItemCount; J++) {
          if ((mItems[J].FsHandle == FsHandle) && IsFallbackPath (mItems[J].Path)) {
            goto NextEntry;
          }
        }
      }

      /* 标签：目录末段 + 文件名，太长就截断 */
      UnicodeSPrint (
        mItems[mItemCount].Label,
        sizeof (mItems[mItemCount].Label),
        L"%s",
        Info->FileName
        );

      mItemCount++;
    }
NextEntry:
    continue;
  }

  FreePool (Buf);
}

//
// 诊断：打印单个文件系统的卷标、容量、以及根目录前若干条目。
//
// 目的：把「扫不到 efi」拆成可区分的几种情况 ——
//   卷标/容量出来但根目录空   → Fat 绑上了但目录读不出（分区格式或驱动问题）
//   卷标为乱码/GetInfo 失败   → SimpleFileSystem 是假的，底下没有真实 FS
//   根目录有条目但没有 efi     → 卡是好的，问题在递归或文件命名
//   压根没有这个 fs           → SdccDxe 没枚举出卡
//
#define DIAG_MAX_SHOW  10

//
// 诊断文本缓冲。
// 关键：CollectBootItems 在 DrawMenu 之前跑，而 DrawMenu 一上来就 ClearScreen，
// 直接 OutputString 打出来的东西会被擦掉（踩过一次）。所以这里先攒着，
// 等 DrawMenu 画完菜单再一次性吐到屏幕上。
//
#include "FileBrowser.h"

#define DIAG_TEXT_MAX  6144
STATIC CHAR16  mDiagText[DIAG_TEXT_MAX];
STATIC UINTN   mDiagLen = 0;

STATIC
VOID
DbyDiagAppend (
  IN CONST CHAR16  *Text
  )
{
  UINTN  Len;

  if ((Text == NULL) || (mDiagLen >= DIAG_TEXT_MAX - 1)) {
    return;
  }

  Len = StrLen (Text);
  if (mDiagLen + Len >= DIAG_TEXT_MAX) {
    Len = DIAG_TEXT_MAX - 1 - mDiagLen;
  }

  CopyMem (mDiagText + mDiagLen, Text, Len * sizeof (CHAR16));
  mDiagLen           += Len;
  mDiagText[mDiagLen] = L'\0';
}

STATIC
VOID
DbyW09DiagFs (
  IN UINTN                            Index,
  IN EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs
  )
{
  EFI_STATUS             Status;
  EFI_FILE_PROTOCOL     *Root;
  VOID                  *Buf;
  UINTN                  BufSize;
  EFI_FILE_SYSTEM_INFO  *SysInfo;
  EFI_FILE_INFO         *Info;
  CHAR16                 Line[200];
  UINTN                  Count;
  UINTN                  Shown;

  Root = NULL;
  Status = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (Status) || (Root == NULL)) {
    UnicodeSPrint (Line, sizeof (Line), L"  [fs%d] OpenVolume FAILED (%r)\r\n", (UINT32)Index, Status);
    DbyDiagAppend (Line);
    return;
  }

  /* ---- 卷标 + 容量 ---- */
  Buf = NULL;
  BufSize = SIZE_OF_EFI_FILE_SYSTEM_INFO + 512;
  Buf = AllocatePool (BufSize);
  if (Buf != NULL) {
    Status = Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &BufSize, Buf);
    if (!EFI_ERROR (Status)) {
      SysInfo = (EFI_FILE_SYSTEM_INFO *)Buf;
      UnicodeSPrint (
        Line,
        sizeof (Line),
        L"  [fs%d] vol=\"%s\" total=%dMB free=%dMB\r\n",
        (UINT32)Index,
        SysInfo->VolumeLabel,
        (UINT32)(SysInfo->VolumeSize / (1024ULL * 1024ULL)),
        (UINT32)(SysInfo->FreeSpace  / (1024ULL * 1024ULL))
        );
      DbyDiagAppend (Line);
    } else {
      UnicodeSPrint (Line, sizeof (Line), L"  [fs%d] GetInfo(FsInfo) FAILED (%r)\r\n", (UINT32)Index, Status);
      DbyDiagAppend (Line);
    }

    FreePool (Buf);
  }

  /* ---- 根目录前 DIAG_MAX_SHOW 个条目 ---- */
  Buf = AllocatePool (DIR_BUF_SIZE);
  if (Buf == NULL) {
    Root->Close (Root);
    return;
  }

  Count = 0;
  Shown = 0;
  while ((Count < MAX_DIR_ENTRIES) && (Shown < DIAG_MAX_SHOW)) {
    BufSize = DIR_BUF_SIZE;
    Status  = Root->Read (Root, &BufSize, Buf);
    if (EFI_ERROR (Status) || (BufSize == 0)) {
      if (EFI_ERROR (Status)) {
        UnicodeSPrint (Line, sizeof (Line), L"        Read FAILED (%r)\r\n", Status);
        DbyDiagAppend (Line);
      }

      break;
    }

    Info = (EFI_FILE_INFO *)Buf;
    Count++;

    if (IsDotEntry (Info->FileName)) {
      continue;
    }

    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) {
      UnicodeSPrint (Line, sizeof (Line), L"        <DIR> %s\r\n", Info->FileName);
    } else {
      UnicodeSPrint (Line, sizeof (Line), L"        %8d  %s\r\n", (UINT32)Info->FileSize, Info->FileName);
    }

    DbyDiagAppend (Line);
    Shown++;
  }

  if ((Shown == 0) && !EFI_ERROR (Status)) {
    DbyDiagAppend (L"        (root dir is EMPTY)\r\n");
  }

  FreePool (Buf);
  Root->Close (Root);
}

//
// 诊断：列出所有「磁盘级」BlockIo 设备（跳过分区级），带 DevicePath 文本和容量。
//
// 这是判断 SD 卡问题的关键一层：
//   有 BlockIo 但没有对应的 SimpleFileSystem  → 卡枚举出来了，缺 PartitionDxe/Fat
//   压根没有 SD 相关 BlockIo                  → SdccDxe 这一层就没工作
//
//
// 读 DbySdccDxe 留下的诊断变量。
// 那个驱动跑在 BDS 之前、本机没串口、ConOut 也没就绪，所以它把结果写进 UEFI 变量，
// 我们在这里取出来显示。
//
STATIC
VOID
DbyW09DiagSdcc (
  VOID
  )
{
  DbyDiagAppend (L"  [sdcc] R47 / menu init / PIO / SDCC2 08804000\r\n");
}

STATIC
VOID
DbyW09DiagBlockIo (
  VOID
  )
{
  EFI_STATUS                        Status;
  EFI_HANDLE                       *Handles;
  UINTN                             Count;
  UINTN                             Index;
  UINTN                             Removable;
  UINTN                             Shown;
  EFI_BLOCK_IO_PROTOCOL            *Bio;
  EFI_DEVICE_PATH_TO_TEXT_PROTOCOL *D2T;
  CHAR16                           *Text;
  CHAR16                            Line[300];
  UINT64                            Bytes;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    DbyDiagAppend (L"  [blk] no BlockIo handles\r\n");
    return;
  }

  //
  // 第一遍：数可移动介质。
  // RemovableMedia 是关键判据 ——
  //   UFS 整盘/分区 → FALSE
  //   SD 卡 / U 盘   → TRUE
  // 这个数字为 0 就说明 SD 卡压根没枚举出来，不用再数那 80 多个 UFS 分区。
  //
  Removable = 0;
  for (Index = 0; Index < Count; Index++) {
    Bio = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Bio))) {
      continue;
    }

    if ((Bio->Media != NULL) && (Bio->Media->MediaPresent) && (Bio->Media->RemovableMedia)) {
      Removable++;
    }
  }

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [blk] BlockIo handles = %d, removable = %d\r\n",
    (UINT32)Count,
    (UINT32)Removable
    );
  DbyDiagAppend (Line);

  if (Removable == 0) {
    DbyDiagAppend (L"        (no removable media at all -> SD controller enumerated nothing)\r\n");
    FreePool (Handles);
    return;
  }

  //
  // 第二遍：只列可移动设备（含分区，带上 LogicalPartition 标记）。
  //
  D2T = NULL;
  gBS->LocateProtocol (&gEfiDevicePathToTextProtocolGuid, NULL, (VOID **)&D2T);

  Shown = 0;
  for (Index = 0; (Index < Count) && (Shown < 16); Index++) {
    Bio = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Bio))) {
      continue;
    }

    if ((Bio->Media == NULL) || (!Bio->Media->MediaPresent) || (!Bio->Media->RemovableMedia)) {
      continue;
    }

    Bytes = (Bio->Media->LastBlock + 1) * Bio->Media->BlockSize;
    Text  = NULL;
    if (D2T != NULL) {
      Text = D2T->ConvertDevicePathToText (DevicePathFromHandle (Handles[Index]), FALSE, FALSE);
    }

    UnicodeSPrint (
      Line,
      sizeof (Line),
      L"  [rmv%d]%s %dMB  %s\r\n",
      (UINT32)Shown,
      Bio->Media->LogicalPartition ? L" P" : L"  ",
      (UINT32)(Bytes / (1024ULL * 1024ULL)),
      (Text != NULL) ? Text : L"(no path)"
      );
    DbyDiagAppend (Line);

    if (Text != NULL) {
      FreePool (Text);
    }

    Shown++;
  }

  FreePool (Handles);
}

//
// SD 栈只在第一次扫描前拉起一次；后续 CollectBootItems()（启动文件返回后重扫）
// 不再重复 install override / 注册设备 / ConnectController。
//
STATIC BOOLEAN  mSdStackProbed = FALSE;
STATIC BOOLEAN  mReusedController = FALSE;

STATIC EFI_HANDLE DbyFindSdcc2 (EFI_HANDLE *Handles, UINTN Count);

STATIC
VOID
DbyW09ClockProbe (
  VOID
  );

STATIC
VOID
DbyW09AppendSdSummary (
  VOID
  );

STATIC
VOID
CollectBootItems (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                      *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;

  mItemCount     = 0;
  mFsHandleCount = 0;
  mFsOpenCount   = 0;
  mDiagLen       = 0;
  mDiagText[0]   = L'\0';

  //
  // ★ 必须先拉起 SD 栈、再扫 SimpleFileSystem。
  //   原先把 DbyW09ClockProbe() 放在 DrawMenu() 末尾：
  //     CollectBootItems() 先扫（此时卡还没枚举）→ DrawMenu() 才 connect
  //   ⇒ 即使 SD 栈成功，本轮菜单也看不到卡上的文件，必须重启一次
  //     或等下轮 CollectBootItems()（只有启动过文件返回才会再跑）。
  //   现在顺序改成：ClockProbe（含 connect 3 次）→ 扫描 FS。
  //
  if (!mSdStackProbed) {
    EFI_HANDLE *Devices = NULL;
    UINTN DeviceCount = 0;
    if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEdkiiNonDiscoverableDeviceProtocolGuid,
                                             NULL, &DeviceCount, &Devices))) {
      mSdStackProbed = (BOOLEAN)(DbyFindSdcc2 (Devices, DeviceCount) != NULL);
      mReusedController = mSdStackProbed;
      FreePool (Devices);
    }
  }
  if (!mSdStackProbed) {
    DbyW09ClockProbe ();
    mSdStackProbed = TRUE;
  }

  /* 先看自研 SD 驱动的自检结果 */
  DbyW09DiagSdcc ();

  /* 再列块设备 —— 这一层决定 SD 卡到底枚举出来没有 */
  DbyW09DiagBlockIo ();

  /* 把 SD 栈的关键返回值打进固定摘要（会被 DrawMenu 在 ClearScreen 之后显示） */
  if (mReusedController) {
    DbyDiagAppend (L"  [R47] Reusing registered SDCC2; no hardware reset.\r\n");
  } else {
    DbyW09AppendSdSummary ();
  }
  Handles        = NULL;
  Count          = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return;
  }

  mFsHandleCount = Count;

  for (Index = 0; (Index < Count) && (mItemCount < MAX_ITEMS); Index++) {
    Fs   = NULL;
    Root = NULL;

    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiSimpleFileSystemProtocolGuid,
                    (VOID **)&Fs
                    );
    if (EFI_ERROR (Status) || (Fs == NULL)) {
      continue;
    }

    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status) || (Root == NULL)) {
      continue;         /* 这个分区打不开 —— 跳过，不影响其它 */
    }

    AddVolume (Handles[Index], Root, Index);
    mFsOpenCount++;
    Root->Close (Root);
    DbyW09DiagFs (Index, Fs);
  }

  // Reserve the removable boot paths first, before a large vendor tree
  // can fill the shortcut list. Keep root handles at their original indices.
  for (Index = 0; Index < mFsOpenCount && mItemCount < MAX_ITEMS; Index++) {
    EFI_FILE_PROTOCOL *BootFile;

    Status = gBS->HandleProtocol (mItems[Index].FsHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (Status) || EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
      continue;
    }

    Status = Root->Open (Root, &BootFile, (CHAR16 *)mFallbackPath, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR (Status)) {
      BootFile->Close (BootFile);
      mItems[mItemCount].Kind = MenuEfi;
      mItems[mItemCount].FsHandle = mItems[Index].FsHandle;
      DbyCopyStr (mItems[mItemCount].Path, mFallbackPath);
      UnicodeSPrint (mItems[mItemCount].Label, sizeof (mItems[mItemCount].Label), L"%s BOOTAA64", mItems[Index].Label);
      mItemCount++;
    }

    Root->Close (Root);
  }

  // Keep all volume roots accessible even when shortcuts fill the menu.
  for (Index = 0; Index < mFsOpenCount && mItemCount < MAX_ITEMS; Index++) {
    if (!EFI_ERROR (gBS->HandleProtocol (mItems[Index].FsHandle, &gEfiSimpleFileSystemProtocolGuid,
                                        (VOID **)&Fs)) && !EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
      ScanDirectory (mItems[Index].FsHandle, Root, L"", 0);
      Root->Close (Root);
    }
  }

  FreePool (Handles);
}

STATIC
UINTN
TotalItemCount (
  VOID
  )
{
  return mItemCount + (mVolume == NULL ? 2 : 0);      /* Log + Exit */
}

/* ================= SDCC2 时钟实时探针 ================= */
//
// 为什么放在 App 而不是 DXE 驱动里：
//   DXE 早期的内存映射和权限不确定，驱动一旦 data abort 就再也留不下任何痕迹；
//   这里是 App，跑在 BDS 之后，映射完整，而且 Out->OutputString 是实时生效的 ——
//   崩在哪一步，屏幕就停在那一行，等于自己指认问题。
//
// 所有地址与位定义都对着主线 Linux 核过：
//   drivers/clk/qcom/gcc-sm8250.c   SDCC2 时钟组在 GCC 偏移 0x114000；
//                                   gcc_sdcc2_apps_clk.enable_reg = 0x14004；
//                                   gcc_sdcc2_ahb_clk.enable_reg  = 0x14008；
//                                   gcc_sdcc2_apps_clk_src.cmd_rcgr = 0x1400c；
//                                   gpll0 在偏移 0x52018，bit0 = enable
//   drivers/clk/qcom/clk-branch.c   CBCR: bit0=EN(可写), bit31=CLK_OFF(只读状态)
//   drivers/clk/qcom/clk-rcg2.c     CFG_RCGR 的 div 是 half-divider：
//                                     写 hid = pre_div*2-1，读 rate = 父*2/(hid+1)
//                                     50MHz: src=1(GPLL0_MAIN 600M), hid=23 → /12
//
#define DBY_GCC_SDCC2_BCR         0x00114000U
#define DBY_GCC_SDCC2_CBCR_CORE   0x00114004U
#define DBY_GCC_SDCC2_CBCR_IFACE  0x00114008U
#define DBY_GCC_SDCC2_RCG_CMD     0x0011400CU
#define DBY_GCC_SDCC2_RCG_CFG     0x00114010U
// #define DBY_GCC_GPLL0_ENABLE   0x00152018U   /* 禁用：DXE 早期未映射，读会 data abort */

#define DBY_SDHCI_BASE            0x08804000U
#define DBY_SDHCI_ARGUMENT        0x08
#define DBY_SDHCI_TRANSFER_MODE   0x0C
#define DBY_SDHCI_COMMAND         0x0E
#define DBY_SDHCI_RESPONSE        0x10
#define DBY_SDHCI_PRESENT_STATE   0x24
#define DBY_SDHCI_HOST_CONTROL       0x28
#define DBY_SDHCI_POWER_CONTROL      0x29
#define DBY_SDHCI_CLOCK_CONTROL      0x2C
#define DBY_SDHCI_TIMEOUT_CONTROL    0x2E
#define DBY_SDHCI_INT_STATUS         0x30
#define DBY_SDHCI_NORMAL_INT_ENABLE  0x34
#define DBY_SDHCI_ERROR_INT_ENABLE   0x36
#define DBY_SDHCI_NORMAL_INT_SIGNAL  0x38
#define DBY_SDHCI_ERROR_INT_SIGNAL   0x3A
#define DBY_SDHCI_CAPABILITIES       0x40
#define DBY_SDHCI_VERSION            0xFE

#define DBY_SDCC_PWRCTL_STATUS       0x240
#define DBY_SDCC_PWRCTL_CLEAR        0x248
#define DBY_SDCC_PWRCTL_CTL          0x24C
#define DBY_SDCC_PWRCTL_ACK          0x5U

#define DBY_PWRCTL_BUS_OFF           BIT0
#define DBY_PWRCTL_BUS_ON            BIT1
#define DBY_PWRCTL_IO_LOW            BIT2
#define DBY_PWRCTL_IO_HIGH           BIT3
#define DBY_PWRCTL_REQUEST_MASK      0x0FU
#define DBY_PWRCTL_BUS_FAIL          BIT1
#define DBY_PWRCTL_IO_FAIL           BIT3
#define DBY_CBCR_EN               BIT0
#define DBY_CBCR_OFF              BIT31

#define DBY_RCG_CFG_50MHZ         0x00000117U

//
// TLMM（kona 分 west/south/north 三个窗口，GPIO77 和 SDC2 都在 north 0x0F900000）
//   GPIO 77  = north + 0x4D * 0x1000 = 0x0F94D000，ctl 在 +0x00、输入电平在 +0x04
//   SDC2 引脚组（clk/cmd/data 四根）= 0x0F9B7000
// 为什么必须量它：Linux 的 sdhci-msm 给这个控制器打了 BROKEN_CARD_DETECTION quirk
// —— 内建卡检测是坏的，卡检测只能靠 GPIO 77 这根线。UEFI 里没人读设备树的
// cd-gpios，于是 PRESENT_STATE bit16 永远不会有反应，表现为 card=0。
//
#define DBY_TLMM_GPIO77_CTL       0x0F94D000U
#define DBY_TLMM_GPIO77_IO        0x0F94D004U
#define DBY_TLMM_SDC2_CTL         0x0F9B7000U

// SM8250 shared-memory Command DB. MemoryMapLib reserves this uncached region;
// parse only the table and never issue RPMh requests from this diagnostic.
#define DBY_CMD_DB_BASE           0x80860000U
#define DBY_CMD_DB_SIZE           0x00020000U
#define DBY_CMD_DB_HEADER_SIZE   0x90U
#define DBY_CMD_DB_DATA_OFF       DBY_CMD_DB_HEADER_SIZE
#define DBY_CMD_DB_MAX_SLAVES     8U
#define DBY_CMD_DB_MAX_ENTRIES    512U
#define DBY_CMD_DB_SLAVE_OFF      0x08U
#define DBY_CMD_DB_SLAVE_SIZE     0x10U
#define DBY_CMD_DB_ENTRY_SIZE     0x18U
#define DBY_CMD_DB_MAGIC          0x0C0330DBU

// SM8250 APPS_RSC (v2) and RPMh VRM register layout, from Linux
// drivers/regulator/qcom-rpmh-regulator.c.  RSC DRV2 is inside the
// APSS_HM MMIO mapping (0x17800000..0x25581000) already reserved by
// MemoryMapLib.  TCS 0 is the active-only command transport.
#define DBY_RSC_DRV2_BASE         0x18220000U
#define DBY_RSC_TCS_BASE          0x0D00U
#define DBY_RSC_IRQ_STATUS        (DBY_RSC_TCS_BASE + 0x04U)
#define DBY_RSC_IRQ_CLEAR         (DBY_RSC_TCS_BASE + 0x08U)
#define DBY_RSC_TCS0              (DBY_RSC_TCS_BASE + 0x000U)
#define DBY_RSC_TCS_WAIT_FOR_DONE 0x10U
#define DBY_RSC_TCS_CONTROL       0x14U
#define DBY_RSC_TCS_STATUS        0x18U
#define DBY_RSC_TCS_ENABLED       0x1CU
#define DBY_RSC_TCS_CMD0          0x30U
#define DBY_RSC_TCS_CMD0_STATUS   0x3CU
#define DBY_RSC_TCS_ACTIVE        (1U << 16)
#define DBY_RSC_TCS_TRIGGER       (1U << 24)
#define DBY_RSC_MSGID_WRITE_WAIT  (8U | (1U << 8) | (1U << 16))
#define DBY_RSC_CMD_COMPL         (1U << 16)

#define DBY_VRM_REG_VOLTAGE       0x0U
#define DBY_VRM_REG_ENABLE        0x4U
#define DBY_VRM_REG_MODE          0x8U
#define DBY_PMIC5_LDO_MODE_HPM    7U
#define DBY_SD_LDO_VOLTAGE_MV     2960U

#define CK_SPIN_MAX               400

/* SDC2 clk(14/6) cmd(11/3) data(9/0)：pull 两位、drive 三位，同 U-Boot pinctrl-qcom */
#define DBY_SDC2_PINS_PULL_MASK   ((3U << 14) | (3U << 11) | (3U << 9))
#define DBY_SDC2_PINS_DRV_MASK    ((7U << 6) | (7U << 3) | (7U << 0))
#define DBY_SDC2_PINS_VALUE       ((7U << 6) | (3U << 11) | (4U << 3) | (3U << 9) | (4U << 0))

/* Qualcomm PMIC protocol GUIDs: probe presence only; do not call opaque handlers here. */

//
// 屏幕只有固定行数，前面步骤一多就会把关键结果顶出可视区。
// 这里把判定要用的几个结果留下来，最后统一打一份摘要钉在屏幕末尾。
//
STATIC EFI_STATUS  mSdConn1   = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSdConn2   = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSdConn3   = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSdReg     = EFI_NOT_STARTED;
STATIC BOOLEAN     mSdOvDone  = FALSE;
STATIC BOOLEAN     mSdNonDiscFound = FALSE;
// 9b 的结果要留到末尾摘要里打。屏幕上步骤输出太多，实时打印的那几行会被
// 后面的驱动名列表顶出可视区 —— 用户报「没有 after enable」就是这么来的。
STATIC BOOLEAN     mSd9bRan       = FALSE;
STATIC EFI_STATUS  mSd9bSupported = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSd9bStart     = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSd9bPciBefore = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSd9bPciAfter  = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSd9bAttr      = EFI_NOT_STARTED;
STATIC UINT32      mSd9bCaps      = 0xDEADBEEF;
STATIC UINT32      mSd9bVer       = 0xDEAD;

//
// 9 段现场（App 运行后）的状态，也要进摘要 —— 否则 9 段那些 CKSAY
// 会被 DrawMenu() 的 ClearScreen 擦掉，只剩「connect=Not Found」无法判因。
//
STATIC UINTN       mSdNonDiscHandles = 0;
STATIC BOOLEAN     mSdDevPathOk      = FALSE;
STATIC BOOLEAN     mSdPciBefore9     = FALSE;
STATIC EFI_STATUS  mSdConn9          = EFI_NOT_STARTED;
STATIC BOOLEAN     mSdPciAfter9      = FALSE;
STATIC BOOLEAN     mSdTypeSdhci      = FALSE;
STATIC UINTN       mSdDriverBindings = 0;
STATIC BOOLEAN     mSdCpuArch        = FALSE;
STATIC EFI_STATUS  mSdOpenByDriver   = EFI_NOT_STARTED;
STATIC UINT32      mSdCaps           = 0;
STATIC UINT32      mSdVer            = 0;
STATIC UINT32      mSdPresent        = 0;
STATIC BOOLEAN     mSdClkStable      = FALSE;
STATIC UINT16      mSdClkCtrl        = 0;
STATIC BOOLEAN     mSdMmcFound       = FALSE;
STATIC EFI_STATUS  mSdMmcSup         = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSdMmcStart       = EFI_NOT_STARTED;
STATIC BOOLEAN     mSdDxeFound       = FALSE;
STATIC EFI_STATUS  mSdDxeSup         = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSdDxeStart       = EFI_NOT_STARTED;
STATIC BOOLEAN     mSdGuidDone       = FALSE;
STATIC BOOLEAN     mSdPmicVerFound   = FALSE;
STATIC BOOLEAN     mSdPmicVregFound  = FALSE;
STATIC UINT32      mSdPinsBefore     = 0;
STATIC UINT32      mSdPinsAfter      = 0;
STATIC UINT32      mSdPwrCtlBefore   = 0;
STATIC UINT32      mSdPwrCtlAfterClear = 0;
STATIC UINT32      mSdPwrCtlFinal    = 0;
STATIC UINT32      mSdPwrAck         = 0;
STATIC BOOLEAN     mSdRpmh9Ok        = FALSE;
STATIC BOOLEAN     mSdRpmh6Ok        = FALSE;
STATIC UINT32      mSdRpmhTcsStatus  = 0;
STATIC UINT32      mSdRpmhFailedAddr = 0;
STATIC UINT32      mSdRpmhFailedVal  = 0;
STATIC BOOLEAN     mSdWarmTried      = FALSE;
STATIC BOOLEAN     mSdWarmCandidate  = FALSE;
STATIC BOOLEAN     mSdWarmKept       = FALSE;
STATIC UINT32      mSdWarmPresent    = 0;
STATIC UINT16      mSdWarmClock      = 0;
STATIC UINT8       mSdWarmPower      = 0;
STATIC UINT8       mSdPowerControl   = 0;
STATIC UINT32      mSdCmdDbMagic     = 0;
STATIC UINT32      mSdCmdDbVersion   = 0;
STATIC UINT32      mSdLdoc6Addr      = 0;
STATIC UINT32      mSdLdoc6AuxLen    = 0;
STATIC UINT32      mSdLdoc6Aux0      = 0;
STATIC UINT32      mSdLdoc9Addr      = 0;
STATIC UINT32      mSdLdoc9AuxLen    = 0;
STATIC UINT32      mSdLdoc9Aux0      = 0;
STATIC EFI_STATUS  mSdRaw0Status     = EFI_NOT_STARTED;
STATIC EFI_STATUS  mSdRaw8Status     = EFI_NOT_STARTED;
STATIC UINT32      mSdRaw0Int        = 0;
STATIC UINT32      mSdRaw8Int        = 0;
STATIC UINT32      mSdRaw8Resp       = 0;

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
  设备被绑定时执行。此时 MMIO 已由 NonDiscoverablePciDeviceDxe 映射好，
  读寄存器不会 data abort。

  只做读校验，绝不在里写任何 SDHCI 寄存器 —— 写操作交给 SdMmcPciHcDxe，
  它会先确认设备可用再动手。指纹不合格就返回错误让绑定失败。
**/
STATIC
EFI_STATUS
EFIAPI
DbySdDeviceInitialize (
  IN  NON_DISCOVERABLE_DEVICE  *This
  )
{
  UINTN   Base;
  UINT32  Caps;
  UINT16  Ver;
  UINT32  MaxCur;

  Base = (UINTN)DBY_APP_SDCC_BASE;

  Caps   = MmioRead32 (Base + 0x40);              /* SDHCI_CAPABILITIES */
  Ver    = MmioRead16 (Base + 0xFE);              /* SDHCI_VERSION: 16 位，32 位读会 ASSERT */
  MaxCur = MmioRead32 (Base + 0x48);              /* SDHCI_MAX_CURRENT */

  if ((Caps == 0) || (Caps == 0xFFFFFFFF)) {
    return EFI_DEVICE_ERROR;
  }

  if (((Ver & 0xFF) < 0x02) || ((Ver & 0xFF) > 0x05)) {
    return EFI_DEVICE_ERROR;
  }

  if (MaxCur == 0xFFFFFFFF) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

//
// SiliciumPkg.dsc.inc:112-114 明确设置了
//   gEfiMdePkgTokenSpaceGuid.PcdComponentNameDisable|TRUE
//   gEfiMdePkgTokenSpaceGuid.PcdComponentName2Disable|TRUE
// 所以本固件里所有驱动都没有 ComponentName/ComponentName2 协议，
// 按名字找驱动永远找不到。改从 EFI_LOADED_IMAGE_PROTOCOL.FilePath
// 的 FV 文件节点 GUID 识别驱动镜像。
//
STATIC CONST EFI_GUID  mDbyNonDiscFileGuid = {
  0x71FD84CD, 0x353B, 0x464D, { 0xB7, 0xA4, 0x6E, 0xA7, 0xB9, 0x69, 0x95, 0xCB }
};
STATIC CONST EFI_GUID  mDbySdMmcFileGuid = {
  0x8E325979, 0x3FE1, 0x4927, { 0xAA, 0xE2, 0x8F, 0x5C, 0x4B, 0xD2, 0xAF, 0x0D }
};
STATIC CONST EFI_GUID  mDbySdDxeFileGuid = {
  0x430AC2F7, 0xEEC6, 0x4093, { 0x94, 0xF7, 0x9F, 0x82, 0x5A, 0x7C, 0x1C, 0x40 }
};
STATIC CONST EFI_GUID  mDbyPmicVersionGuid = {
  0x4684800A, 0x2755, 0x4EDC, { 0xB4, 0x43, 0x7F, 0x8C, 0xEB, 0x32, 0x39, 0xD3 }
};
STATIC CONST EFI_GUID  mDbyPmicVregGuid = {
  0x22D38D3D, 0xE8B6, 0x4F8F, { 0x9C, 0x26, 0xBC, 0xEB, 0x07, 0xD6, 0xCB, 0x68 }
};

/**
  驱动镜像是否就是从 FileGuid 这个 FV 文件加载的。
  只看 LoadedImage.FilePath 里 MEDIA_PIWG_FW_FILE_DP 节点的 FvFileName GUID。
**/
STATIC
BOOLEAN
DbyLoadedImageHasFvGuid (
  IN EFI_HANDLE      ImageHandle,
  IN CONST EFI_GUID  *FileGuid
  )
{
  EFI_LOADED_IMAGE_PROTOCOL         *Loaded;
  EFI_DEVICE_PATH_PROTOCOL          *Dp;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH *Node;
  UINTN                             i;

  if (ImageHandle == NULL) {
    return FALSE;
  }

  Loaded = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)) ||
      (Loaded == NULL) || (Loaded->FilePath == NULL)) {
    return FALSE;
  }

  Dp = Loaded->FilePath;
  for (i = 0; (i < 64) && !IsDevicePathEnd (Dp); i++) {
    if ((DevicePathType (Dp) == MEDIA_DEVICE_PATH) &&
        (DevicePathSubType (Dp) == MEDIA_PIWG_FW_FILE_DP) &&
        (DevicePathNodeLength (Dp) == sizeof (MEDIA_FW_VOL_FILEPATH_DEVICE_PATH))) {
      Node = (MEDIA_FW_VOL_FILEPATH_DEVICE_PATH *)Dp;
      if (CompareGuid (&Node->FvFileName, FileGuid)) {
        return TRUE;
      }
    }

    Dp = NextDevicePathNode (Dp);
  }

  return FALSE;
}

STATIC
EFI_DRIVER_BINDING_PROTOCOL *
DbyFindDriverBindingByGuid (
  IN CONST EFI_GUID  *FileGuid
  )
{
  EFI_HANDLE                   *Handles;
  UINTN                        Count;
  UINTN                        i;
  EFI_DRIVER_BINDING_PROTOCOL  *Db;

  Handles = NULL;
  Count   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiDriverBindingProtocolGuid, NULL, &Count, &Handles)) ||
      (Handles == NULL)) {
    return NULL;
  }

  for (i = 0; i < Count; i++) {
    Db = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiDriverBindingProtocolGuid, (VOID **)&Db)) || (Db == NULL)) {
      continue;
    }

    if (DbyLoadedImageHasFvGuid (Db->ImageHandle, FileGuid) ||
        DbyLoadedImageHasFvGuid (Db->DriverBindingHandle, FileGuid)) {
      FreePool (Handles);
      return Db;
    }
  }

  FreePool (Handles);
  return NULL;
}

/**
  先按 GUID 找已 dispatch 的 DriverBinding；找不到时再从 FV 里
  LoadImage + StartImage 那个驱动文件（正常 DXE dispatch 应该已做过；
  这里兜底「驱动在 FV 但没被 dispatch」的情况）。
**/
STATIC
EFI_DRIVER_BINDING_PROTOCOL *
DbyFindOrLoadDriverBinding (
  IN CONST EFI_GUID  *FileGuid
  )
{
  EFI_DRIVER_BINDING_PROTOCOL       *Db;
  EFI_HANDLE                        *Fvs;
  UINTN                             N;
  UINTN                             i;
  EFI_FIRMWARE_VOLUME2_PROTOCOL     *Fv;
  EFI_STATUS                        Status;
  UINTN                             Size;
  EFI_FV_FILETYPE                   Type;
  EFI_FV_FILE_ATTRIBUTES            Attr;
  UINT32                            Auth;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH Node;
  EFI_DEVICE_PATH_PROTOCOL          *Dp;
  EFI_HANDLE                        ImageHandle;
  UINTN                             ExitSize;
  CHAR16                            *ExitData;

  Db = DbyFindDriverBindingByGuid (FileGuid);
  if (Db != NULL) {
    return Db;
  }

  Fvs = NULL;
  N   = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiFirmwareVolume2ProtocolGuid, NULL, &N, &Fvs)) ||
      (Fvs == NULL)) {
    return NULL;
  }

  for (i = 0; i < N; i++) {
    Fv = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Fvs[i], &gEfiFirmwareVolume2ProtocolGuid, (VOID **)&Fv)) || (Fv == NULL)) {
      continue;
    }

    Status = Fv->ReadFile (Fv, (EFI_GUID *)FileGuid, NULL, &Size, &Type, &Attr, &Auth);
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (DevicePathFromHandle (Fvs[i]) == NULL) {
      break;
    }

    ZeroMem (&Node, sizeof (Node));
    EfiInitializeFwVolDevicepathNode (&Node, (EFI_GUID *)FileGuid);
    Dp = AppendDevicePathNode (DevicePathFromHandle (Fvs[i]), (EFI_DEVICE_PATH_PROTOCOL *)&Node);
    if (Dp == NULL) {
      break;
    }

    ImageHandle = NULL;
    Status      = gBS->LoadImage (FALSE, gImageHandle, Dp, NULL, 0, &ImageHandle);
    FreePool (Dp);
    if (!EFI_ERROR (Status)) {
      ExitSize = 0;
      ExitData = NULL;
      Status   = gBS->StartImage (ImageHandle, &ExitSize, &ExitData);
      if (ExitData != NULL) {
        FreePool (ExitData);
      }
    }

    break;
  }

  if (Fvs != NULL) {
    FreePool (Fvs);
  }

  return DbyFindDriverBindingByGuid (FileGuid);
}

STATIC
BOOLEAN
DbyDirectStartByGuid (
  IN  CONST EFI_GUID  *FileGuid,
  IN  EFI_HANDLE      Controller,
  OUT EFI_STATUS      *Sup,
  OUT EFI_STATUS      *Started
  )
{
  EFI_DRIVER_BINDING_PROTOCOL  *Db;

  *Sup     = EFI_NOT_STARTED;
  *Started = EFI_NOT_STARTED;
  Db       = DbyFindOrLoadDriverBinding (FileGuid);
  if (Db == NULL) {
    return FALSE;
  }

  *Sup = Db->Supported (Db, Controller, NULL);
  if (*Sup == EFI_ALREADY_STARTED) {
    *Started = EFI_ALREADY_STARTED;
  }
  if (!EFI_ERROR (*Sup)) {
    *Started = Db->Start (Db, Controller, NULL);
  }

  return TRUE;
}

/**
  Read the reserved Qualcomm Command DB without invoking RPMh or PMIC services.
  Return the resource address and the first aux dword for an exact 8-byte ID.
  The structure layout is shared with Linux drivers/soc/qcom/cmd-db.c and the
  local DBY WOA cmd-db diagnostic readers. No command is submitted by this code.
**/
STATIC
BOOLEAN
DbyCmdDbReadResource (
  IN  CONST CHAR8  *Name,
  OUT UINT32       *Address,
  OUT UINT32       *AuxLength,
  OUT UINT32       *Aux0
  )
{
  volatile CONST UINT8  *Db;
  UINT32                Magic;
  UINT32                DataStart;
  UINT32                Slave;
  UINT32                HeaderSize;
  UINT32                Count;
  UINT32                HeaderOffset;
  UINT32                DataOffset;
  UINT32                Entry;
  UINT32                Offset;
  UINT32                Length;
  UINT32                i;
  UINT8                 Id[8];
  BOOLEAN               Match;

  *Address   = 0;
  *AuxLength = 0;
  *Aux0      = 0;
  Db = (volatile CONST UINT8 *)(UINTN)DBY_CMD_DB_BASE;

  Magic = (UINT32)Db[4] | ((UINT32)Db[5] << 8) | ((UINT32)Db[6] << 16) | ((UINT32)Db[7] << 24);
  mSdCmdDbVersion = (UINT32)Db[0] | ((UINT32)Db[1] << 8) | ((UINT32)Db[2] << 16) | ((UINT32)Db[3] << 24);
  mSdCmdDbMagic   = Magic;
  if (Magic != DBY_CMD_DB_MAGIC) {
    return FALSE;
  }

  // Fixed header: 8-byte version/magic + eight 16-byte slave descriptors +
  // 8-byte checksum/reserved footer.

  HeaderSize = DBY_CMD_DB_HEADER_SIZE;
  DataStart  = DBY_CMD_DB_DATA_OFF;
  SetMem (Id, sizeof (Id), 0);
  for (i = 0; (i < sizeof (Id)) && (Name[i] != '\0'); i++) {
    Id[i] = (UINT8)Name[i];
  }

  for (Slave = 0; Slave < DBY_CMD_DB_MAX_SLAVES; Slave++) {
    UINT32  SlaveOff;
    UINT32  j;
    UINT32  TableStart;
    UINT32  AuxStart;

    SlaveOff = DBY_CMD_DB_SLAVE_OFF + Slave * DBY_CMD_DB_SLAVE_SIZE;
    if ((SlaveOff + DBY_CMD_DB_SLAVE_SIZE) > HeaderSize) {
      break;
    }

    // struct rsc_hdr: slv_id, header_offset, data_offset, count, version.
    if ((Db[SlaveOff] | Db[SlaveOff + 1]) == 0) {
      continue;
    }

    HeaderOffset = (UINT32)Db[SlaveOff + 2] | ((UINT32)Db[SlaveOff + 3] << 8);
    DataOffset   = (UINT32)Db[SlaveOff + 4] | ((UINT32)Db[SlaveOff + 5] << 8);
    Count        = (UINT32)Db[SlaveOff + 6] | ((UINT32)Db[SlaveOff + 7] << 8);
    if ((Count == 0) || (Count > DBY_CMD_DB_MAX_ENTRIES) ||
        (HeaderOffset > (DBY_CMD_DB_SIZE - DataStart)) ||
        (DataOffset > (DBY_CMD_DB_SIZE - DataStart)) ||
        ((Count * DBY_CMD_DB_ENTRY_SIZE) > (DBY_CMD_DB_SIZE - DataStart - HeaderOffset)))
    {
      continue;
    }

    TableStart = DataStart + HeaderOffset;
    AuxStart   = DataStart + DataOffset;
    for (j = 0; j < Count; j++) {
      UINT32  k;

      Offset = TableStart + j * DBY_CMD_DB_ENTRY_SIZE;
      if ((Offset + DBY_CMD_DB_ENTRY_SIZE) > DBY_CMD_DB_SIZE) {
        break;
      }

      Match = TRUE;
      for (k = 0; k < sizeof (Id); k++) {
        if (Db[Offset + k] != Id[k]) {
          Match = FALSE;
          break;
        }
      }

      if (!Match) {
        continue;
      }

      // cmd_db_entry: name[8], priority[2], address(u32), len(u16), offset(u16).
      *Address = (UINT32)Db[Offset + 16] | ((UINT32)Db[Offset + 17] << 8) |
                 ((UINT32)Db[Offset + 18] << 16) | ((UINT32)Db[Offset + 19] << 24);
      Length = (UINT32)Db[Offset + 20] | ((UINT32)Db[Offset + 21] << 8);
      Offset = (UINT32)Db[Offset + 22] | ((UINT32)Db[Offset + 23] << 8);
      if ((AuxStart > DBY_CMD_DB_SIZE) ||
          (Offset > (DBY_CMD_DB_SIZE - AuxStart)) ||
          (Length > (DBY_CMD_DB_SIZE - AuxStart - Offset)))
      {
        *Address = 0;
        return FALSE;
      }

      *AuxLength = Length;
      if (Length >= sizeof (UINT32)) {
        Entry   = AuxStart + Offset;
        *Aux0   = (UINT32)Db[Entry] | ((UINT32)Db[Entry + 1] << 8) |
                  ((UINT32)Db[Entry + 2] << 16) | ((UINT32)Db[Entry + 3] << 24);
      }

      return TRUE;
    }
  }

  return FALSE;
}

STATIC
VOID
DbyCmdDbProbeSdLdos (
  VOID
  )
{
  (VOID)DbyCmdDbReadResource ("ldoc6", &mSdLdoc6Addr, &mSdLdoc6AuxLen, &mSdLdoc6Aux0);
  (VOID)DbyCmdDbReadResource ("ldoc9", &mSdLdoc9Addr, &mSdLdoc9AuxLen, &mSdLdoc9Aux0);
}

/**
  Submit one 32-bit write through the APPS_RSC v2 TCS0 transport and wait for
  the command completion bit. Every wait is bounded; TCS0 is only used when it
  already reports idle, and it is released again on every exit path.
**/
STATIC
BOOLEAN
DbyRpmhVrmWriteOne (
  IN UINT32  Address,
  IN UINT32  Value
  )
{
  UINT32  Ctl;
  UINT32  CmdStatus;
  UINTN   i;
  UINTN   TcsBase;
  UINTN   RscBase;

  RscBase = DBY_RSC_DRV2_BASE;
  TcsBase = RscBase + DBY_RSC_TCS0;

  for (i = 0; i < 100; i++) {
    mSdRpmhTcsStatus = MmioRead32 (TcsBase + DBY_RSC_TCS_STATUS);
    if ((mSdRpmhTcsStatus & BIT0) != 0) {
      break;
    }

    gBS->Stall (1000);
  }

  if (i == 100) {
    mSdRpmhFailedAddr = Address;
    mSdRpmhFailedVal  = Value;
    return FALSE;
  }

  MmioWrite32 (RscBase + DBY_RSC_IRQ_CLEAR, 1);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_CMD0 + 0x00, DBY_RSC_MSGID_WRITE_WAIT);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_CMD0 + 0x04, Address);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_CMD0 + 0x08, Value);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_WAIT_FOR_DONE, 1);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_ENABLED, 1);
  MemoryFence ();

  Ctl = MmioRead32 (TcsBase + DBY_RSC_TCS_CONTROL);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_CONTROL, Ctl & ~(DBY_RSC_TCS_ACTIVE | DBY_RSC_TCS_TRIGGER));
  MmioWrite32 (TcsBase + DBY_RSC_TCS_CONTROL, (Ctl & ~DBY_RSC_TCS_TRIGGER) | DBY_RSC_TCS_ACTIVE);
  MmioWrite32 (
    TcsBase + DBY_RSC_TCS_CONTROL,
    (Ctl & ~DBY_RSC_TCS_TRIGGER) | DBY_RSC_TCS_ACTIVE | DBY_RSC_TCS_TRIGGER
    );
  MemoryFence ();

  CmdStatus = 0;
  for (i = 0; i < 100; i++) {
    CmdStatus = MmioRead32 (TcsBase + DBY_RSC_TCS_CMD0_STATUS);
    if ((CmdStatus & DBY_RSC_CMD_COMPL) != 0) {
      break;
    }

    if ((MmioRead32 (RscBase + DBY_RSC_IRQ_STATUS) & BIT0) != 0) {
      CmdStatus = MmioRead32 (TcsBase + DBY_RSC_TCS_CMD0_STATUS);
      break;
    }

    gBS->Stall (1000);
  }

  mSdRpmhTcsStatus = MmioRead32 (TcsBase + DBY_RSC_TCS_STATUS);
  Ctl = MmioRead32 (TcsBase + DBY_RSC_TCS_CONTROL);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_CONTROL, Ctl & ~(DBY_RSC_TCS_ACTIVE | DBY_RSC_TCS_TRIGGER));
  MmioWrite32 (TcsBase + DBY_RSC_TCS_ENABLED, 0);
  MmioWrite32 (TcsBase + DBY_RSC_TCS_WAIT_FOR_DONE, 0);
  MmioWrite32 (RscBase + DBY_RSC_IRQ_CLEAR, 1);
  MemoryFence ();

  if ((CmdStatus & DBY_RSC_CMD_COMPL) == 0) {
    mSdRpmhFailedAddr = Address;
    mSdRpmhFailedVal  = Value;
    return FALSE;
  }

  return TRUE;
}

STATIC
BOOLEAN
DbyRpmhEnableSdLdos (
  VOID
  )
{
  mSdRpmh9Ok        = FALSE;
  mSdRpmh6Ok        = FALSE;
  mSdRpmhFailedAddr = 0;
  mSdRpmhFailedVal  = 0;

  if ((mSdLdoc9Addr == 0) || (mSdLdoc6Addr == 0)) {
    return FALSE;
  }

  // Power the card rails at 2.96 V in high-performance mode. The VRM
  // consumes millivolts, so 2960 is the encoded payload.
  mSdRpmh9Ok = (BOOLEAN)(
    DbyRpmhVrmWriteOne (mSdLdoc9Addr + DBY_VRM_REG_VOLTAGE, DBY_SD_LDO_VOLTAGE_MV) &&
    DbyRpmhVrmWriteOne (mSdLdoc9Addr + DBY_VRM_REG_MODE, DBY_PMIC5_LDO_MODE_HPM) &&
    DbyRpmhVrmWriteOne (mSdLdoc9Addr + DBY_VRM_REG_ENABLE, 1)
    );
  if (!mSdRpmh9Ok) {
    return FALSE;
  }

  mSdRpmh6Ok = (BOOLEAN)(
    DbyRpmhVrmWriteOne (mSdLdoc6Addr + DBY_VRM_REG_VOLTAGE, DBY_SD_LDO_VOLTAGE_MV) &&
    DbyRpmhVrmWriteOne (mSdLdoc6Addr + DBY_VRM_REG_MODE, DBY_PMIC5_LDO_MODE_HPM) &&
    DbyRpmhVrmWriteOne (mSdLdoc6Addr + DBY_VRM_REG_ENABLE, 1)
    );

  return (BOOLEAN)(mSdRpmh9Ok && mSdRpmh6Ok);
}

/**
  r4 之后硬件侧还差两件事：
    1. SDC2 的 clk/cmd/data 特殊 pingroup 在 0x0F9B7000（NORTH+0xB7000）。
       U-Boot DBY-W09 DT：clk bias-disable + drive 16；cmd/data bias-pull-up + drive 10。
    2. PM8150L 的 LDO9(VMMC) / LDO6(VQMMC) 要 2.96V 且使能，mode 用 NPM/HPM。
       通过 EFIPmicVersion 找 PM8150L 的 PmicDeviceIndex，再用 EFIPmicVreg 设置。
**/
STATIC
VOID
DbyW09PowerAndPins (
  VOID
  )
{
  UINT32                    Reg;
  EFI_STATUS  Status;
  VOID        *Protocol;

  //
  // ① 引脚：只改 U-Boot DT 里用到的 pull/drive 字段，保留寄存器其他位。
  //
  mSdPinsBefore = MmioRead32 ((UINTN)DBY_TLMM_SDC2_CTL);
  Reg = (mSdPinsBefore & ~(DBY_SDC2_PINS_PULL_MASK | DBY_SDC2_PINS_DRV_MASK)) | DBY_SDC2_PINS_VALUE;
  MmioWrite32 ((UINTN)DBY_TLMM_SDC2_CTL, Reg);
  mSdPinsAfter = MmioRead32 ((UINTN)DBY_TLMM_SDC2_CTL);

  //
  // PMIC protocol entry points are synchronous opaque firmware code and cannot
  // be safely timed out here. r5 stopped in this phase. Keep the protocol check
  // only (no PMIC method calls) until the SD path is proven safe; voltage rails
  // remain whatever the platform firmware configured.
  //
  Protocol = NULL;
  Status = gBS->LocateProtocol ((EFI_GUID *)&mDbyPmicVersionGuid, NULL, &Protocol);
  mSdPmicVerFound = (BOOLEAN)(!EFI_ERROR (Status) && (Protocol != NULL));
  Protocol = NULL;
  Status = gBS->LocateProtocol ((EFI_GUID *)&mDbyPmicVregGuid, NULL, &Protocol);
  mSdPmicVregFound = (BOOLEAN)(!EFI_ERROR (Status) && (Protocol != NULL));

  // Let the next checkpoint line become visible before entering raw MMIO probe.
  gBS->Stall (10000);
}

STATIC
EFI_STATUS
DbyW09SdRawCmd (
  IN  UINT8   CmdIndex,
  IN  UINT32  Arg,
  IN  UINT16  Flags,
  OUT UINT32  *IntOut,
  OUT UINT32  *RespOut
  )
{
  UINT16      Cmd;
  UINT32      Int;
  UINTN       i;
  EFI_STATUS  Status;

  Status = EFI_TIMEOUT;
  Int    = 0;
  for (i = 0; i < CK_SPIN_MAX; i++) {
    if ((MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_PRESENT_STATE)) & 0x3) == 0) {
      break;
    }

    gBS->Stall (100);
  }

  if (i == CK_SPIN_MAX) {
    if (IntOut != NULL) {
      *IntOut = Int;
    }

    if (RespOut != NULL) {
      *RespOut = 0;
    }

    return EFI_TIMEOUT;
  }

  MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_ARGUMENT), Arg);
  MmioWrite16 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_TRANSFER_MODE), 0);
  MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_INT_STATUS), 0xFFFFFFFF);
  Cmd = (UINT16)(((UINT16)CmdIndex << 8) | Flags);
  MmioWrite16 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_COMMAND), Cmd);

  for (i = 0; i < 1000; i++) {
    Int = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_INT_STATUS));
    if ((Int & 0xFFFF0000U) != 0) {
      Status = EFI_DEVICE_ERROR;
      break;
    }

    if ((Int & BIT0) != 0) {
      Status = EFI_SUCCESS;
      break;
    }

    gBS->Stall (100);
  }

  if (IntOut != NULL) {
    *IntOut = Int;
  }

  if (RespOut != NULL) {
    *RespOut = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_RESPONSE));
  }

  return Status;
}

/**
  在 SdMmcPciHcDxe 启动前，用 400kHz 直接发 CMD0/CMD8。
  目的：把「卡/供电/引脚」与「EDK2 栈」分开 ——
    · CMD8 回 0x1AA  → 卡在、供电和引脚没问题，问题在 EDK2/驱动；
    · CMD8 超时      → 供电、pinctrl、时钟或卡槽硬件仍需区分；
  测完关 SD clock，SdMmc 自己会再做 reset/init；这一行为尚待真机验证。
**/
STATIC
VOID
DbyW09CaptureWarmState (
  VOID
  )
{
  mSdWarmPresent = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_PRESENT_STATE));
  mSdWarmClock   = MmioRead16 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_CLOCK_CONTROL));
  mSdWarmPower   = MmioRead8 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_POWER_CONTROL));
  mSdWarmCandidate =
    (BOOLEAN)(((mSdWarmClock & (BIT0 | BIT1 | BIT2)) == (BIT0 | BIT1 | BIT2)) &&
              ((mSdWarmPower & BIT0) != 0) &&
              ((mSdWarmPresent & (BIT0 | BIT1)) == 0));
}

STATIC
VOID
DbyW09SdRawProbe (
  VOID
  )
{
  UINTN    PwrSpin;
  UINT32   PendingPwr;
  BOOLEAN  BusAckOk;

  // Warm-handoff experiment: inspect existing state before any PWRCTL clear,
  // clock write or host reset. If clock+bus power already look live, return
  // without modifying the controller and let the SD DXE stack take over.
  mSdWarmTried = FALSE;
  mSdWarmKept = FALSE;
  DbyW09CaptureWarmState ();

  // This app runs before SdMmcPciHcDxe/SdDxe have initialized a card RCA.
  // If the host's clock and bus-power state are already live, do not clear
  // SDCC PWRCTL, retune the card clock, or re-vote the rails; leave the
  // controller exactly as handed to us and let the standard DXE stack issue
  // CMD0/CMD8. CMD13 is only legal after a card RCA has been assigned, so it
  // is intentionally not sent from this pre-driver checkpoint.
  if (mSdWarmCandidate) {
    mSdWarmKept = TRUE;
    mSdRaw0Status = EFI_NOT_READY;
    mSdRaw8Status = EFI_NOT_READY;
    return;
  }

  // A cold clock and/or no bus-power state were observed. Preserve the
  // existing cold-init flow below; it clears PWRCTL and configures 400 kHz.
  // Since the hardware condition itself is clear, it does not need CMD13 RCA
  // probing (the card has not been initialized or assigned an RCA yet).
    mSdWarmTried = TRUE;

  // Clear only requests actually pending at entry. Never clear all bits.
  mSdPwrCtlBefore = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_STATUS)) & DBY_PWRCTL_REQUEST_MASK;
  PendingPwr = mSdPwrCtlBefore;
  mSdPwrAck = 0;
  for (PwrSpin = 0; (PwrSpin < 10) && (PendingPwr != 0); PwrSpin++) {
    MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_CLEAR), PendingPwr);
    gBS->Stall (10);
    PendingPwr = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_STATUS)) & DBY_PWRCTL_REQUEST_MASK;
  }

  mSdPwrCtlAfterClear = PendingPwr;
  if (mSdPwrCtlAfterClear != 0) {
    mSdPwrCtlFinal = mSdPwrCtlAfterClear;
    mSdRaw0Status = EFI_NOT_READY;
    mSdRaw8Status = EFI_NOT_READY;
    return;
  }

  // On SM8250 v5 the SDHCI power IRQ is a host-to-firmware request. The RPMh
  // VRM votes above are only sent when the command DB gives real ldoc6/ldoc9
  // addresses; a successful acknowledgement is therefore tied to completed
  // TCS transactions, not a blind ACK.
  mSdPowerControl = MmioRead8 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_POWER_CONTROL));
  MmioWrite8 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_TIMEOUT_CONTROL), 0x0E);
  gBS->Stall (10000);

  mSdPwrCtlFinal = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_STATUS)) & DBY_PWRCTL_REQUEST_MASK;
  BusAckOk = FALSE;
  if ((mSdPwrCtlFinal & DBY_PWRCTL_BUS_ON) != 0) {
    if (mSdRpmh9Ok && mSdRpmh6Ok &&
        ((mSdPwrCtlFinal & (DBY_PWRCTL_IO_LOW | DBY_PWRCTL_IO_HIGH)) == 0))
    {
      mSdPwrAck = (UINT32)(BIT0 | BIT2);
    } else {
      mSdPwrAck = BIT1;
    }

    MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_CTL), mSdPwrAck);
    PendingPwr = mSdPwrCtlFinal;
    for (PwrSpin = 0; (PwrSpin < 10) && (PendingPwr != 0); PwrSpin++) {
      MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_CLEAR), PendingPwr);
      gBS->Stall (10);
      PendingPwr = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_STATUS)) & DBY_PWRCTL_REQUEST_MASK;
    }

    mSdPwrCtlFinal = PendingPwr;
    if ((mSdPwrAck != (UINT32)(BIT0 | BIT2)) || (PendingPwr != 0)) {
      mSdRaw0Status = EFI_NOT_READY;
      mSdRaw8Status = EFI_NOT_READY;
      return;
    }

    BusAckOk = TRUE;
  }

  // For IO voltage changes we also decline; only fixed 3.0V signaling is
  // implemented, with no vqmmc voltage-switch callback.
  if (!BusAckOk && ((mSdPwrCtlFinal & (DBY_PWRCTL_IO_LOW | DBY_PWRCTL_IO_HIGH)) != 0)) {
    mSdPwrAck = BIT3;
    MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_CTL), mSdPwrAck);
    PendingPwr = mSdPwrCtlFinal;
    for (PwrSpin = 0; (PwrSpin < 10) && (PendingPwr != 0); PwrSpin++) {
      MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_CLEAR), PendingPwr);
      gBS->Stall (10);
      PendingPwr = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDCC_PWRCTL_STATUS)) & DBY_PWRCTL_REQUEST_MASK;
    }

    if (PendingPwr != 0) {
      mSdPwrCtlFinal = PendingPwr;
    }
    mSdRaw0Status = EFI_NOT_READY;
    mSdRaw8Status = EFI_NOT_READY;
    return;
  }

  if (!BusAckOk) {
    mSdPwrAck = 0;
  }

  mSdRaw0Status = DbyW09SdRawCmd (0, 0, 0, &mSdRaw0Int, NULL);
  mSdRaw8Status = DbyW09SdRawCmd (
                    8,
                    0x1AA,
                    (UINT16)(BIT1 | BIT3 | BIT4),
                    &mSdRaw8Int,
                    &mSdRaw8Resp
                    );

  MmioWrite32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_INT_STATUS), 0xFFFFFFFF);
  MmioWrite16 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_CLOCK_CONTROL), 0);
}

STATIC
VOID
DbyW09ClockProbe (
  VOID
  )
{
  CHAR16  Line[200];
  UINT32  Bcr;
  UINT32  Core;
  UINT32  Iface;
  UINT32  Rcg;
  UINT32  RcgCmd;
  UINT32  Caps;
  UINT32  Ver;
  UINT32  Present;
  VOID    *Proto;
  EFI_STATUS  Status;
  UINT32  CardDetCtl;
  UINT32  CardDetIo;
  UINT32  SdPinCtl;
  UINT16  ClkCtrl;
  UINTN   Spin;

  #define CKSAY(...)                                       \
    do {                                                   \
      UnicodeSPrint (Line, sizeof (Line), __VA_ARGS__);     \
      gST->ConOut->OutputString (gST->ConOut, Line);        \
    } while (FALSE)

  CKSAY (L"\r\n  [ck] --- SDCC2 clock probe (live) ---\r\n");

  //
  // ① 只读 GCC。0x00100000 起是常开区域，读它不 NOC。
  //
  CKSAY (L"  [ck] 1.read gcc\r\n");
  Bcr = MmioRead32 ((UINTN)DBY_GCC_SDCC2_BCR);
  CKSAY (L"  [ck]   bcr  =0x%08x\r\n", Bcr);
  Core = MmioRead32 ((UINTN)DBY_GCC_SDCC2_CBCR_CORE);
  CKSAY (L"  [ck]   core =0x%08x\r\n", Core);
  Iface = MmioRead32 ((UINTN)DBY_GCC_SDCC2_CBCR_IFACE);
  CKSAY (L"  [ck]   iface=0x%08x\r\n", Iface);
  Rcg = MmioRead32 ((UINTN)DBY_GCC_SDCC2_RCG_CFG);
  CKSAY (L"  [ck]   rcg  =0x%08x\r\n", Rcg);
  //
  // 不再读 GPLL0（0x00152018）。
  //
  // 两个理由，都是实测踩出来的：
  //   ① 该地址在 DXE 早期未映射，读它会 data abort（sdcc5 那轮整个崩掉，
  //      崩在第一次 SetVariable 之前，连诊断变量都没建成）。
  //   ② 更糟的是它带 short-circuit：一旦读回 0（地址未映射时也读回 0，
  //      与"GPLL0 真的没使能"无法区分），后面第 2~10 步的时钟初始化会被
  //      整体跳过，屏幕上看就是 clock=off —— 而真实原因是这段 return，
  //      不是时钟开不起来。
  //
  // 判据改为「RCG 的 UPDATE 位能否自行回落」：能回落就证明派发时钟在跑，
  // 卡住超时同样是明确证据。DbySdccDxe 里的时钟函数用的就是这个判据。
  //
  CKSAY (L"  [ck]   (skip GPLL0 probe - unmapped in this phase, and it short-circuits)\r\n");

  //
  // ② 设源频率 50MHz。只动 [13:0]（div+src+mode），保留高位保留字段。
  //
  CKSAY (L"  [ck] 2.set rcg = 0x117 (50MHz, GPLL0_MAIN/12)\r\n");
  MmioWrite32 ((UINTN)DBY_GCC_SDCC2_RCG_CFG, (Rcg & ~0x3FFFU) | DBY_RCG_CFG_50MHZ);

  CKSAY (L"  [ck] 3.trigger UPDATE\r\n");
  RcgCmd = MmioRead32 ((UINTN)DBY_GCC_SDCC2_RCG_CMD);
  MmioWrite32 ((UINTN)DBY_GCC_SDCC2_RCG_CMD, RcgCmd | BIT0);

  for (Spin = 0; Spin < CK_SPIN_MAX; Spin++) {
    if ((MmioRead32 ((UINTN)DBY_GCC_SDCC2_RCG_CMD) & BIT0) == 0) {
      break;
    }

    gBS->Stall (100);
  }

  CKSAY (
    L"  [ck]   update spin=%d %s\r\n",
    (UINT32)Spin,
    (Spin < CK_SPIN_MAX) ? L"OK" : L"TIMEOUT"
    );

  //
  // ④ iface（AHB）闸门。
  //
  CKSAY (L"  [ck] 4.enable iface\r\n");
  Iface = MmioRead32 ((UINTN)DBY_GCC_SDCC2_CBCR_IFACE);
  MmioWrite32 ((UINTN)DBY_GCC_SDCC2_CBCR_IFACE, Iface | DBY_CBCR_EN);

  for (Spin = 0; Spin < CK_SPIN_MAX; Spin++) {
    Iface = MmioRead32 ((UINTN)DBY_GCC_SDCC2_CBCR_IFACE);
    if (((Iface & DBY_CBCR_EN) != 0) && ((Iface & DBY_CBCR_OFF) == 0)) {
      break;
    }

    gBS->Stall (100);
  }

  CKSAY (
    L"  [ck]   iface=0x%08x spin=%d %s\r\n",
    Iface,
    (UINT32)Spin,
    (Spin < CK_SPIN_MAX) ? L"OK" : L"STUCK"
    );

  //
  // ⑤ core（apps）闸门。
  //
  CKSAY (L"  [ck] 5.enable core\r\n");
  Core = MmioRead32 ((UINTN)DBY_GCC_SDCC2_CBCR_CORE);
  MmioWrite32 ((UINTN)DBY_GCC_SDCC2_CBCR_CORE, Core | DBY_CBCR_EN);

  for (Spin = 0; Spin < CK_SPIN_MAX; Spin++) {
    Core = MmioRead32 ((UINTN)DBY_GCC_SDCC2_CBCR_CORE);
    if (((Core & DBY_CBCR_EN) != 0) && ((Core & DBY_CBCR_OFF) == 0)) {
      break;
    }

    gBS->Stall (100);
  }

  CKSAY (
    L"  [ck]   core=0x%08x spin=%d %s\r\n",
    Core,
    (UINT32)Spin,
    (Spin < CK_SPIN_MAX) ? L"OK" : L"STUCK"
    );

  //
  // ⑥ 时钟通了才去碰 SDCC 寄存器 —— 顺序不能反，反了 NOC。
  //
  CKSAY (L"  [ck] 6.read SDHCI @0x08804000\r\n");
  Caps = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_CAPABILITIES));
  CKSAY (L"  [ck]   caps   =0x%08x\r\n", Caps);
  //
  // 偏移 0xFE 是 16 位寄存器，必须用 MmioRead16 —— 用 32 位读会踩
  // IoLibNoIo.c 的 ASSERT ((address & 3) == 0)，程序当场断言在这里，
  // 于是 caps 打出来了、version/present 永远打不出来。
  //
  Ver = (UINT32)MmioRead16 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_VERSION));
  CKSAY (L"  [ck]   version=0x%04x\r\n", Ver & 0xFFFF);
  Present = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_PRESENT_STATE));
  CKSAY (L"  [ck]   present=0x%08x card=%d\r\n", Present, (UINT32)((Present >> 16) & 1));
  mSdCaps    = Caps;
  mSdVer     = Ver;
  mSdPresent = Present;

  //
  // ⑥b 内部时钟稳定位自检（U-Boot sdhci_set_clock / EDK2 SdMmcHcClockSupply
  //     都是写完 CLOCK_CONTROL.bit0 后等 bit1 Internal Clock Stable）。
  //     如果 GCC RCG 的父 PLL（GPLL0_MAIN）没跑，这里 bit1 永远不会置起 ——
  //     这比看 rcg=0x117 更能证明「SD 时钟真的在打」。
  //     50MHz 源 + divisor=63 (0x3F00) → 396.8kHz，给 SdMmc 之前先自测一次；
  //     随后 SdMmc 的 SdMmcHcClockSupply 会自己 stop+重设，不影响。
  //
  MmioWrite16 ((UINTN)(DBY_SDHCI_BASE + 0x2C), 0);
  ClkCtrl = (UINT16)((0x3F << 8) | BIT0);
  MmioWrite16 ((UINTN)(DBY_SDHCI_BASE + 0x2C), ClkCtrl);
  for (Spin = 0; Spin < CK_SPIN_MAX; Spin++) {
    ClkCtrl = MmioRead16 ((UINTN)(DBY_SDHCI_BASE + 0x2C));
    if ((ClkCtrl & BIT1) != 0) {
      break;
    }

    gBS->Stall (100);
  }

  mSdClkCtrl   = ClkCtrl;
  mSdClkStable = (BOOLEAN)((ClkCtrl & BIT1) != 0);
  CKSAY (
    L"  [ck]   clock-stable=%s clkctrl=0x%04x spin=%d\r\n",
    mSdClkStable ? L"YES" : L"NO",
    (UINT32)ClkCtrl,
    (UINT32)Spin
    );

  //
  // ⑦ 卡检测通道：只读，不写任何一位（先量现状，免得把引脚配错）。
  //
  CKSAY (L"  [ck] 7.read TLMM (card-detect path)\r\n");
  CardDetCtl = MmioRead32 ((UINTN)DBY_TLMM_GPIO77_CTL);
  CKSAY (L"  [ck]   gpio77 ctl=0x%08x\r\n", CardDetCtl);
  CardDetIo = MmioRead32 ((UINTN)DBY_TLMM_GPIO77_IO);
  CKSAY (L"  [ck]   gpio77 io =0x%08x level=%d\r\n", CardDetIo, (UINT32)(CardDetIo & 1));
  SdPinCtl = MmioRead32 ((UINTN)DBY_TLMM_SDC2_CTL);
  CKSAY (L"  [ck]   sdc2 pin ctl=0x%08x\r\n", SdPinCtl);

  //
  // ⑧ 协议探测：这三个协议能不能找到，直接决定卡到底是「没人注册」、
  //    「注册了但没人绑定」、还是「绑定了但握手失败」。
  //      SdMmcOverride  MISSING  -> DbySdccDxe 没走到装协议那步（先看它自己的诊断）
  //      NonDiscoverable MISSING -> 设备没注册给 EDK2
  //      SdMmcPassThru  PRESENT  -> SdMmcPciHcDxe 绑定成功，整条栈通了
  //
  CKSAY (L"  [ck] 8.probe protocols\r\n");
  Proto  = NULL;
  Status = gBS->LocateProtocol (&gEdkiiSdMmcOverrideProtocolGuid, NULL, &Proto);
  CKSAY (L"  [ck]   SdMmcOverride    : %s\r\n", EFI_ERROR (Status) ? L"MISSING" : L"PRESENT");

  Proto  = NULL;
  Status = gBS->LocateProtocol (&gEdkiiNonDiscoverableDeviceProtocolGuid, NULL, &Proto);
  CKSAY (L"  [ck]   NonDiscoverable  : %s\r\n", EFI_ERROR (Status) ? L"MISSING" : L"PRESENT");

  Proto  = NULL;
  Status = gBS->LocateProtocol (&gEfiSdMmcPassThruProtocolGuid, NULL, &Proto);
  CKSAY (L"  [ck]   SdMmcPassThru     : %s\r\n", EFI_ERROR (Status) ? L"MISSING" : L"PRESENT");

  //
  // ⑨ 现场勘查：把 NonDiscoverable 设备 handle 上的协议状态、以及当场
  //    ConnectController 的返回值全打出来。这一层能区分两件事：
  //      · DevicePath 到底装上没有（装了但没有别的协议＝Supported 别处失败）
  //      · ConnectController 现在能不能绑上（能＝DXE 阶段调得太早，
  //        那时 SdMmcPciHcDxe 还没 dispatch；不能＝Supported 本身不过）
  //
  CKSAY (L"  [ck] 9.inspect non-discoverable devices\r\n");
  {
    EFI_HANDLE                        *Devs;
    UINTN                              DevCount;
    UINTN                              i;
    VOID                              *Prot;
    NON_DISCOVERABLE_DEVICE           *Dev;
    EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR *Desc;
    Devs     = NULL;
    DevCount = 0;
    Status   = gBS->LocateHandleBuffer (
                      ByProtocol,
                      &gEdkiiNonDiscoverableDeviceProtocolGuid,
                      NULL,
                      &DevCount,
                      &Devs
                      );
    CKSAY (L"  [ck]   NonDisc handles = %d (status %r)\r\n", (UINT32)DevCount, Status);
    mSdNonDiscHandles = DevCount;

    Prot   = NULL;
    Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, &Prot);
    mSdCpuArch = (BOOLEAN)!EFI_ERROR (Status);
    CKSAY (L"  [ck]   CpuArch          : %s\r\n", mSdCpuArch ? L"PRESENT" : L"MISSING");

    for (i = 0; (Devs != NULL) && (i < DevCount) && (i < 4); i++) {
      Prot   = NULL;
      Status = gBS->HandleProtocol (Devs[i], &gEfiDevicePathProtocolGuid, &Prot);
      CKSAY (L"  [ck]     h%d DevicePath : %s\r\n", (UINT32)i, EFI_ERROR (Status) ? L"NO" : L"YES");
      if (i == 0) {
        mSdDevPathOk = (BOOLEAN)!EFI_ERROR (Status);
      }

      Prot   = NULL;
      Status = gBS->HandleProtocol (Devs[i], &gEfiPciIoProtocolGuid, &Prot);
      CKSAY (L"  [ck]     h%d PciIo      : %s\r\n", (UINT32)i, EFI_ERROR (Status) ? L"NO" : L"YES");
      if (i == 0) {
        mSdPciBefore9 = (BOOLEAN)!EFI_ERROR (Status);
      }

      Status = EFI_NOT_STARTED; // Defer binding until after power and override setup.
      CKSAY (L"  [ck]     h%d Connect    : %r\r\n", (UINT32)i, Status);
      if (i == 0) {
        mSdConn9 = Status;
      }

      Prot   = NULL;
      Status = gBS->HandleProtocol (Devs[i], &gEfiPciIoProtocolGuid, &Prot);
      CKSAY (L"  [ck]     h%d PciIo after: %s\r\n", (UINT32)i, EFI_ERROR (Status) ? L"NO" : L"YES");
      if (i == 0) {
        mSdPciAfter9 = (BOOLEAN)!EFI_ERROR (Status);
      }

      //
      // 直接复现 NonDiscoverablePciDeviceDxe::Supported() 的第一步。
      // 它开头就是 OpenProtocol(..., EFI_OPEN_PROTOCOL_BY_DRIVER)，这一步失败
      // 会立刻 return，后面的 Type / Resources 检查根本不会执行 —— 也就是说
      // ConnectController 报 NOT_FOUND 完全可能只是卡在这里（协议已被别人
      // 以 BY_DRIVER 占用）。量出来就知道 Supported() 到底死在哪一步。
      //
      Dev    = NULL;
      Status = gBS->OpenProtocol (
                      Devs[i],
                      &gEdkiiNonDiscoverableDeviceProtocolGuid,
                      (VOID **)&Dev,
                      gImageHandle,
                      Devs[i],
                      EFI_OPEN_PROTOCOL_BY_DRIVER
      );
      CKSAY (L"  [ck]     h%d OpenByDriver: %r\r\n", (UINT32)i, Status);
      if (i == 0) {
        mSdOpenByDriver = Status;
      }
      if (!EFI_ERROR (Status)) {
        gBS->CloseProtocol (
               Devs[i],
               &gEdkiiNonDiscoverableDeviceProtocolGuid,
               gImageHandle,
               Devs[i]
               );
      }

      //
      // 把整条资源数组走一遍：Supported() 是按 Desc->Len 递进的，
      // 一旦 Len 不对就会跑飞，最后撞到非 MEM 描述符而返回 UNSUPPORTED。
      //
      Dev = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Devs[i], &gEdkiiNonDiscoverableDeviceProtocolGuid, (VOID **)&Dev)) && (Dev != NULL)) {
        if (i == 0) {
          mSdTypeSdhci = CompareGuid (Dev->Type, &gEdkiiNonDiscoverableSdhciDeviceGuid);
        }
        Desc = Dev->Resources;
        if (Desc != NULL) {
          UINTN ri;
          for (ri = 0; (ri < 4) && (Desc->Desc != 0x79); ri++) {
            CKSAY (
              L"  [ck]     res%d Desc=0x%02x ResType=0x%02x Len=0x%x Base=0x%lx RangeLen=0x%lx\r\n",
              (UINT32)ri,
              (UINT32)Desc->Desc,
              (UINT32)Desc->ResType,
              (UINT32)Desc->Len,
              (UINT64)Desc->AddrRangeMin,
              (UINT64)Desc->AddrLen
              );
            if (Desc->Len == 0) {
              CKSAY (L"  [ck]     !! Len=0, 数组不完整\r\n");
              break;
            }

            Desc = (EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR *)((UINT8 *)Desc + Desc->Len + 3);
          }

          CKSAY (L"  [ck]     end tag seen: %s\r\n", (Desc != NULL) && (Desc->Desc == 0x79) ? L"YES" : L"NO");
        }
      }

      //
      // 把 NON_DISCOVERABLE_DEVICE 结构体本身读出来。NonDiscoverablePciDeviceDxe
      // 的 Supported() 只判两件事：Device->Type 是否在它的白名单里、以及
      // Device->Resources 是否全部为 MMIO 描述符。这两样只要一项不对，它就
      // 返回 UNSUPPORTED，于是 ConnectController 得到 NOT_FOUND。
      // 与其猜，不如直接把实际值打出来看。
      //
      Dev = NULL;
      Status = gBS->HandleProtocol (
                      Devs[i],
                      &gEdkiiNonDiscoverableDeviceProtocolGuid,
                      (VOID **)&Dev
                      );
      if (!EFI_ERROR (Status) && (Dev != NULL)) {
        CKSAY (L"  [ck]     h%d Type=%g\r\n", (UINT32)i, Dev->Type);
        CKSAY (L"  [ck]     h%d DmaType=%d Init=%p\r\n",
               (UINT32)i, (UINT32)Dev->DmaType, Dev->Initialize);

        Desc = Dev->Resources;
        if (Desc != NULL) {
          CKSAY (L"  [ck]     h%d Res: Desc=0x%x ResType=0x%x Base=0x%lx Len=0x%lx\r\n",
                 (UINT32)i,
                 (UINT32)Desc->Desc,
                 (UINT32)Desc->ResType,
                 (UINT64)Desc->AddrRangeMin,
                 (UINT64)Desc->AddrLen);
        } else {
          CKSAY (L"  [ck]     h%d Res: NULL\r\n", (UINT32)i);
        }
      } else {
        CKSAY (L"  [ck]     h%d NonDisc protocol unreadable: %r\r\n", (UINT32)i, Status);
      }
    }

    //
    // Devs 的缓冲在第一个块里分配，这里统一释放（上面 Supported() 探测还要用）。
    //
    if (Devs != NULL) {
      FreePool (Devs);
    }
  }

  Proto  = NULL;
  Status = gBS->LocateProtocol (&gEfiSdMmcPassThruProtocolGuid, NULL, &Proto);
  CKSAY (L"  [ck]   PassThru after connect: %s\r\n", EFI_ERROR (Status) ? L"MISSING" : L"PRESENT");

  //
  // ⑨p 硬件侧先补齐：SDC2 pinctrl + PM8150L LDO6/LDO9，然后 400kHz CMD0/CMD8。
  //     这一步放在 SdMmc 启动之前；CMD8 有回 0x1AA 就证明卡、供电、引脚都 OK。
  //
  CKSAY (L"  [ck] 9p.pins + PMIC protocol presence; RPMh VRM vote\r\n");
  DbyW09PowerAndPins ();
  CKSAY (L"  [ck] 9p.pins done=0x%08x->0x%08x PMIC ver=%d vreg=%d\r\n",
         mSdPinsBefore, mSdPinsAfter,
         mSdPmicVerFound ? 1 : 0, mSdPmicVregFound ? 1 : 0);
  DbyCmdDbProbeSdLdos ();
  CKSAY (L"  [ck] 9p.cmddb magic=0x%08x ver=%u ldoc6=%08x aux=%u:%08x ldoc9=%08x aux=%u:%08x\r\n",
         mSdCmdDbMagic, mSdCmdDbVersion,
         mSdLdoc6Addr, mSdLdoc6AuxLen, mSdLdoc6Aux0,
         mSdLdoc9Addr, mSdLdoc9AuxLen, mSdLdoc9Aux0);
  DbyW09CaptureWarmState ();
  if (mSdWarmCandidate) {
    mSdRpmh9Ok = FALSE;
    mSdRpmh6Ok = FALSE;
    CKSAY (L"  [ck] 9p.rpmh skipped: warm host state preserved\r\n");
  } else {
    DbyRpmhEnableSdLdos ();
  }
  CKSAY (L"  [ck] 9p.rpmh ldoc9=%s ldoc6=%s tcs=0x%08x fail=%08x:%08x\r\n",
         mSdRpmh9Ok ? L"OK" : L"FAIL",
         mSdRpmh6Ok ? L"OK" : L"FAIL",
         mSdRpmhTcsStatus, mSdRpmhFailedAddr, mSdRpmhFailedVal);
  CKSAY (L"  [ck] 9p.pwrctl before=0x%08x cleared=0x%08x final=0x%08x pwr=0x%02x ack=0x%x\r\n",
         mSdPwrCtlBefore, mSdPwrCtlAfterClear, mSdPwrCtlFinal,
         (UINT32)mSdPowerControl, mSdPwrAck);
  CKSAY (L"  [ck] 9p.raw probe begin\r\n");
  DbyW09SdRawProbe ();
  CKSAY (L"  [ck] 9p.raw probe done raw0=%r raw8=%r resp=0x%08x\r\n",
         mSdRaw0Status, mSdRaw8Status, mSdRaw8Resp);

  //
  // ⑩ 真正把 SD 栈拉起来 —— 前面 ①-⑨ 全是只读探针，到这一步才写寄存器。
  //
  //   为什么放在 App 而不是 DXE 驱动里：
  //     驱动里 ConnectController 实测三次都返回 EFI_NOT_FOUND，即使把
  //     DbySdccDxe 调到 DXE.inc 最后一位也一样。App 跑在 BDS 之后，那时
  //     NonDiscoverablePciDeviceDxe / SdMmcPciHcDxe / SdDxe 三个 UEFI_DRIVER
  //     必然都已 dispatch、DriverBinding 都已注册，此时 connect 才找得到目标。
  //
  //   顺序不能反：override 必须在注册设备之前装。SdMmcPciHcDxe 是在自己的
  //   DriverBindingStart 里 LocateProtocol 拿这个协议，而那个 Start 正是被
  //   我们的 RegisterNonDiscoverableMmioDevice + ConnectController 触发的。
  //
  CKSAY (L"  [ck] 10.bring up SD stack\r\n");
  {
    EFI_HANDLE           SdHandle;
    EFI_STATUS           S2;
    VOID                *P2;
    S2 = gBS->LocateProtocol (&gEdkiiSdMmcOverrideProtocolGuid, NULL, &P2);
    CKSAY (L"  [ck]    resident SD policy -> %r\r\n", S2);
    mSdOvDone = (BOOLEAN)!EFI_ERROR (S2);

    //
    // ★ 先查有没有已经注册过的 NonDiscoverable SDHCI 设备。
    //
    // DbySdccDxe（DXE 阶段）已经用同一物理地址 0x08804000 注册过一次。
    // 这里若再无脑注册一次，系统里就会出现两个 handle 指向同一个控制器：
    //   · Devs[0] 到底是哪一个不确定，诊断会测到错误的那个
    //   · NonDiscoverable 可能绑了其中一个，SdMmcPciHcDxe 看到两个 PciIo，
    //     绑错或互相干扰 —— ConnectController 返回 NOT_FOUND 完全可能是这样来的
    //
    // 正确做法：有就复用，没有才自己注册。
    //
    SdHandle = NULL;
    S2       = EFI_NOT_FOUND;
    {
      EFI_HANDLE *ExHs;
      UINTN       ExN;

      ExHs = NULL;
      ExN  = 0;
      if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEdkiiNonDiscoverableDeviceProtocolGuid, NULL, &ExN, &ExHs)) &&
          (ExHs != NULL) && ((SdHandle = DbyFindSdcc2 (ExHs, ExN)) != NULL))
      {

        CKSAY (L"  [ck]    reuse existing handle %p (%d found) - 不重复注册\r\n", SdHandle, (UINT32)ExN);
        S2 = EFI_SUCCESS;
        FreePool (ExHs);
      } else {
        if (ExHs != NULL) {
          FreePool (ExHs);
        }

        CKSAY (L"  [ck]    no existing device, register a new one\r\n");
        // Validate while the menu still owns the probe. Registered handles
        // outlive this application and must never point into its image.
        S2 = DbySdDeviceInitialize (NULL);
        if (!EFI_ERROR (S2)) {
          S2 = RegisterNonDiscoverableMmioDevice (
               NonDiscoverableDeviceTypeSdhci,
               NonDiscoverableDeviceDmaTypeNonCoherent,
               NULL,
               &SdHandle,
               1,
               DBY_APP_SDCC_BASE,
               DBY_APP_SDCC_SIZE
               );
        }
      }
    }
    CKSAY (L"  [ck]    register -> %r  handle=%p\r\n", S2, SdHandle);
    mSdReg = S2;

    if (!EFI_ERROR (S2) && (SdHandle != NULL)) {
      S2 = gBS->ConnectController (SdHandle, NULL, NULL, TRUE);
      CKSAY (L"  [ck]    connect #1 -> %r\r\n", S2);
      mSdConn1 = S2;
      mSdConn9 = S2;
      S2 = gBS->ConnectController (SdHandle, NULL, NULL, TRUE);
      CKSAY (L"  [ck]    connect #2 -> %r\r\n", S2);
      mSdConn2 = S2;
      S2 = gBS->ConnectController (SdHandle, NULL, NULL, TRUE);
      CKSAY (L"  [ck]    connect #3 -> %r\r\n", S2);
      mSdConn3 = S2;
    } else {
      CKSAY (L"  [ck]    !! register 失败，不 connect\r\n");
    }

    P2 = NULL;
    S2 = gBS->LocateProtocol (&gEfiSdMmcPassThruProtocolGuid, NULL, &P2);
    CKSAY (L"  [ck]    PassThru now : %s\r\n", EFI_ERROR (S2) ? L"MISSING" : L"PRESENT");

    P2 = NULL;
    S2 = gBS->LocateProtocol (&gEfiBlockIoProtocolGuid, NULL, &P2);
    CKSAY (L"  [ck]    BlockIo  now : %s\r\n", EFI_ERROR (S2) ? L"MISSING" : L"PRESENT");
  }

  //
  // ⑩b ComponentName / ComponentName2 被 SiliciumPkg.dsc.inc 的
  //     PcdComponentNameDisable/PcdComponentName2Disable 置 TRUE 后根本没装，
  //     按驱动名找不到任何 DriverBinding（r3 摘要里 NonDiscDxe=NOT LOADED /
  //     9b NOT RUN 就是这个假阴性）。
  //     改为按 FV 文件 GUID（EFI_LOADED_IMAGE_PROTOCOL.FilePath）认驱动：
  //       71FD84CD = NonDiscoverablePciDeviceDxe
  //       8E325979 = SdMmcPciHcDxe
  //       430AC2F7 = SdDxe
  //     依次 Supported→Start；若 DriverBinding 不在数据库里，再从 FV
  //     LoadImage+StartImage 把它拉起来。最后 Connect 可移动 BlockIo 手柄，
  //     把 PartitionDxe / Fat 也绑上；紧接着 CollectBootItems() 扫文件系统。
  //
  CKSAY (L"  [ck] 10b.direct start by FV file GUID (names disabled by PCD)\r\n");
  {
    EFI_HANDLE            *Hdls;
    UINTN                 HN;
    EFI_HANDLE            SdHandle;
    EFI_STATUS            Sup;
    EFI_STATUS            Started;
    EFI_STATUS            S2;
    EFI_PCI_IO_PROTOCOL   *PciIo;
    UINT32                Cc;
    UINT16                Cv;
    UINTN                 Pass;
    EFI_HANDLE            *Bhs;
    UINTN                 BN;
    UINTN                 Bi;
    EFI_BLOCK_IO_PROTOCOL *Bio;
    EFI_HANDLE           *PassHandles;
    UINTN                PassCount;

    Hdls = NULL;
    HN   = 0;
    PassHandles = NULL;
    PassCount = 0;
    if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEdkiiNonDiscoverableDeviceProtocolGuid, NULL, &HN, &Hdls)) ||
        (Hdls == NULL) || ((SdHandle = DbyFindSdcc2 (Hdls, HN)) == NULL)) {
      if (Hdls != NULL) { FreePool (Hdls); }
      CKSAY (L"  [ck]    no NonDisc device handle\r\n");
      mSdGuidDone = TRUE;
    } else {

      FreePool (Hdls);

      PciIo = NULL;
      S2    = gBS->HandleProtocol (SdHandle, &gEfiPciIoProtocolGuid, (VOID **)&PciIo);
      mSd9bPciBefore = S2;
      mSd9bPciAfter  = S2;
      CKSAY (L"  [ck]    PciIo before direct-start: %r\r\n", S2);

      if (DbyDirectStartByGuid (&mDbyNonDiscFileGuid, SdHandle, &Sup, &Started)) {
        mSdNonDiscFound = TRUE;
        mSd9bRan        = TRUE;
        mSd9bSupported  = Sup;
        mSd9bStart      = Started;
        CKSAY (L"  [ck]    NonDisc GUID: Supported=%r Start=%r\r\n", Sup, Started);
      } else {
        CKSAY (L"  [ck]    NonDisc GUID: driver image/DriverBinding NOT FOUND\r\n");
      }

      //
      // NonDisc 的 Initialize 指纹回调在 PciIo 首次 Attributes(Enable) 时触发。
      // 这一步顺便验证 PciIo 是真的装上了；返回错误不会让 Start 失败。
      //
      PciIo = NULL;
      S2    = gBS->HandleProtocol (SdHandle, &gEfiPciIoProtocolGuid, (VOID **)&PciIo);
      mSd9bPciAfter = S2;
      if (!EFI_ERROR (S2) && (PciIo != NULL)) {
        mSd9bAttr = PciIo->Attributes (PciIo, EfiPciIoAttributeOperationEnable, EFI_PCI_DEVICE_ENABLE, NULL);
        Cc        = MmioRead32 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_CAPABILITIES));
        Cv        = (UINT16)MmioRead16 ((UINTN)(DBY_SDHCI_BASE + DBY_SDHCI_VERSION));
        mSd9bCaps = Cc;
        mSd9bVer  = Cv;
        CKSAY (L"  [ck]    PciIo after: PRESENT Attributes->%r caps=0x%08x ver=0x%04x\r\n",
               mSd9bAttr, Cc, (UINT32)Cv);
      } else {
        CKSAY (L"  [ck]    PciIo after direct-start: MISSING (%r)\r\n", S2);
      }

      // NonDiscoverable may have installed PciIo only during the first
      // connection pass. Give the remaining bindings one clean retry after
      // PciIo is visible; SdMmcPciHcDxe otherwise reports NOT_STARTED while
      // its Supported path was evaluated before the host existed.
      S2 = gBS->ConnectController (SdHandle, NULL, NULL, TRUE);
      CKSAY (L"  [ck]    pre-SdMmc reconnect -> %r\r\n", S2);

      //
      // SdMmcPciHcDxe：必须在 PciIo 存在后调用；它的 Start 会安装
      // gEfiSdMmcPassThruProtocolGuid，随后 SdDxe 才能 Supported 成功。
      //
      if (DbyDirectStartByGuid (&mDbySdMmcFileGuid, SdHandle, &Sup, &Started)) {
        mSdMmcFound = TRUE;
        mSdMmcSup   = Sup;
        mSdMmcStart = Started;
        CKSAY (L"  [ck]    SdMmc GUID: Supported=%r Start=%r\r\n", Sup, Started);
        if (Sup == EFI_ALREADY_STARTED) {
          mSdMmcStart = EFI_SUCCESS;
          CKSAY (L"  [ck]    SdMmc is already started; PassThru is expected\r\n");
        }
        if ((Started == EFI_NOT_STARTED) || (Started == EFI_NOT_READY) || (Started == EFI_NOT_FOUND)) {
          S2 = gBS->ConnectController (SdHandle, NULL, NULL, TRUE);
          CKSAY (L"  [ck]    SdMmc retry reconnect -> %r\r\n", S2);
          if (DbyDirectStartByGuid (&mDbySdMmcFileGuid, SdHandle, &Sup, &Started)) {
            mSdMmcSup   = Sup;
            mSdMmcStart = Started;
            CKSAY (L"  [ck]    SdMmc retry: Supported=%r Start=%r\r\n", Sup, Started);
          }
        }
      } else {
        CKSAY (L"  [ck]    SdMmc GUID: driver image/DriverBinding NOT FOUND\r\n");
      }

      // SdDxe does not bind to the NonDiscoverable/PciIo controller.  Its
      // controller is the handle that owns SdMmcPassThru.  The old code used
      // SdHandle here, so Supported succeeded only accidentally and Start
      // returned NOT_FOUND.  Enumerate the real PassThru handles and bind
      // SdDxe on each one.
      if (!EFI_ERROR (gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiSdMmcPassThruProtocolGuid,
                        NULL,
                        &PassCount,
                        &PassHandles
                        )) && (PassHandles != NULL)) {
        CKSAY (L"  [ck]    PassThru handles=%d; binding SdDxe on those handles\r\n", (UINT32)PassCount);
      } else {
        PassCount = 0;
        CKSAY (L"  [ck]    PassThru handles=0; LocateHandleBuffer failed/missing\r\n");
      }

      //
      // SdDxe：按 PassThru 绑定并产出 BlockIo / 子手柄。
      //
      if (PassCount > 0) {
        for (Bi = 0; Bi < PassCount; Bi++) {
          S2 = gBS->ConnectController (PassHandles[Bi], NULL, NULL, TRUE);
          CKSAY (L"  [ck]    PassThru[%d]=%p Connect->%r\r\n", (UINT32)Bi, PassHandles[Bi], S2);
          if (DbyDirectStartByGuid (&mDbySdDxeFileGuid, PassHandles[Bi], &Sup, &Started)) {
            mSdDxeFound = TRUE;
            mSdDxeSup   = Sup;
            mSdDxeStart = Started;
            CKSAY (L"  [ck]    SdDxe[%d] Supported=%r Start=%r\r\n", (UINT32)Bi, Sup, Started);
            if (!EFI_ERROR (Started) || (Started == EFI_ALREADY_STARTED)) {
              break;
            }
          } else {
            CKSAY (L"  [ck]    SdDxe[%d] binding NOT FOUND\r\n", (UINT32)Bi);
          }
        }
        if (!mSdDxeFound) {
          CKSAY (L"  [ck]    SdDxe: no PassThru handle accepted\r\n");
        }
      } else {
        CKSAY (L"  [ck]    SdDxe skipped: no SdMmcPassThru handle\r\n");
      }

      if (PassHandles != NULL) {
        FreePool (PassHandles);
      }

      mSdGuidDone = TRUE;

      //
      // 先递归 Connect 一次控制器（standard BDS 语义），再把所有「可移动 + 有介质」
      // 的 BlockIo 手柄连 3 遍：第 1 遍 PartitionDxe 绑整卡、第 2 遍 Fat 绑分区，
      // 第 3 遍收尾。下一句 CollectBootItems() 的 SimpleFileSystem 扫描就能看到卡。
      //
      S2 = gBS->ConnectController (SdHandle, NULL, NULL, TRUE);
      CKSAY (L"  [ck]    recursive ConnectController -> %r\r\n", S2);

      for (Pass = 0; Pass < 3; Pass++) {
        Bhs = NULL;
        BN  = 0;
        if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &BN, &Bhs)) ||
            (Bhs == NULL)) {
          break;
        }

        for (Bi = 0; Bi < BN; Bi++) {
          Bio = NULL;
          if (EFI_ERROR (gBS->HandleProtocol (Bhs[Bi], &gEfiBlockIoProtocolGuid, (VOID **)&Bio)) ||
              (Bio == NULL) || (Bio->Media == NULL)) {
            continue;
          }

          if (!Bio->Media->MediaPresent || !Bio->Media->RemovableMedia) {
            continue;
          }

          S2 = gBS->ConnectController (Bhs[Bi], NULL, NULL, TRUE);
          CKSAY (L"  [ck]    pass%d blockio%02d connect -> %r\r\n", (UINT32)Pass, (UINT32)Bi, S2);
        }

        FreePool (Bhs);
      }
    }
  }

  //
  // ⑪ 只统计 DriverBinding 总数；PCD 把 ComponentName/Name2 全关了，
  //    名字不可用（按 FV GUID 找驱动见 ⑩b）。
  //
  CKSAY (L"  [ck] 11.driver binding count\r\n");
  {
    EFI_HANDLE  *DH;
    UINTN       DN;
    EFI_STATUS  S3;

    DH = NULL;
    DN = 0;
    S3 = gBS->LocateHandleBuffer (ByProtocol, &gEfiDriverBindingProtocolGuid, NULL, &DN, &DH);
    CKSAY (L"  [ck]    total=%d (%r)\r\n", (UINT32)DN, S3);
    mSdDriverBindings = DN;
    if (DH != NULL) {
      FreePool (DH);
    }
  }

  //
  // 摘要钉在最后几行，保证滚屏也看得到。
  //
  CKSAY (L"\r\n  ===== SUMMARY =====\r\n");
  CKSAY (L"  override   : %s\r\n", mSdOvDone ? L"OK" : L"FAIL");
  CKSAY (L"  register   : %r\r\n", mSdReg);
  CKSAY (L"  connect 1  : %r\r\n", mSdConn1);
  CKSAY (L"  connect 2  : %r\r\n", mSdConn2);
  CKSAY (L"  connect 3  : %r\r\n", mSdConn3);
  CKSAY (L"  NonDiscDxe : %s\r\n", mSdNonDiscFound ? L"LOADED" : L"NOT LOADED");
  CKSAY (L"--- 9b direct call ---\r\n");
  if (mSd9bRan) {
    CKSAY (L"  its Support: %r\r\n", mSd9bSupported);
    CKSAY (L"  its Start  : %r\r\n", mSd9bStart);
    CKSAY (L"  PciIo pre  : %r\r\n", mSd9bPciBefore);
    CKSAY (L"  PciIo post : %r\r\n", mSd9bPciAfter);
    CKSAY (L"  Attributes : %r\r\n", mSd9bAttr);
    if (mSd9bCaps != 0xDEADBEEF) {
      CKSAY (L"  caps       : 0x%08x\r\n", mSd9bCaps);
      CKSAY (L"  ver        : 0x%04x\r\n", mSd9bVer);
    } else {
      CKSAY (L"  caps       : (未读到)\r\n");
    }
  } else {
    CKSAY (L"  !! 9b 未执行（没找到 non-discoverable 驱动或设备）\r\n");
  }

  Proto  = NULL;
  Status = gBS->LocateProtocol (&gEfiSdMmcPassThruProtocolGuid, NULL, &Proto);
  CKSAY (L"  PassThru   : %s\r\n", EFI_ERROR (Status) ? L"MISSING" : L"PRESENT");

  Proto  = NULL;
  Status = gBS->LocateProtocol (&gEfiBlockIoProtocolGuid, NULL, &Proto);
  CKSAY (L"  BlockIo    : %s\r\n", EFI_ERROR (Status) ? L"MISSING" : L"PRESENT");
  CKSAY (L"  ===================\r\n");

  CKSAY (L"  [ck] --- done ---\r\n");

  #undef CKSAY
}

/**
  把 SD 栈的关键结果追加进 mDiagText。
  DbyW09ClockProbe() 里的 CKSAY 是实时打印的，会先被后面的 ClearScreen 擦掉；
  这份摘要由 DrawMenu() 在 ClearScreen 之后和菜单一起显示。
**/
STATIC
VOID
DbyW09AppendSdSummary (
  VOID
  )
{
  EFI_STATUS  Status;
  VOID        *Proto;
  CHAR16      Line[240];

  DbyDiagAppend (L"  ===== SD STACK =====\r\n");
  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] override=%s register=%r conn1=%r conn2=%r conn3=%r\r\n",
    mSdOvDone ? L"OK" : L"FAIL",
    mSdReg,
    mSdConn1,
    mSdConn2,
    mSdConn3
    );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] RPMH ldoc9=%s ldoc6=%s tcs=%08x fail=%08x:%08x warm=%d cand=%d kept=%d ps=%08x clk=%04x pwr=%02x\r\n",
    mSdRpmh9Ok ? L"OK" : L"FAIL",
    mSdRpmh6Ok ? L"OK" : L"FAIL",
    mSdRpmhTcsStatus,
    mSdRpmhFailedAddr,
    mSdRpmhFailedVal,
    mSdWarmTried ? 1 : 0,
    mSdWarmCandidate ? 1 : 0,
    mSdWarmKept ? 1 : 0,
    mSdWarmPresent,
    (UINT32)mSdWarmClock,
    (UINT32)mSdWarmPower
    );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] NonDiscDxe(GUID)=%s\r\n",
    mSdNonDiscFound ? L"LOADED" : L"NOT LOADED"
    );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] GUIDpath=%s SdMmc found=%s Sup=%r Start=%r | SdDxe found=%s Sup=%r Start=%r\r\n",
    mSdGuidDone ? L"YES" : L"NO",
    mSdMmcFound ? L"YES" : L"NO",
    mSdMmcSup,
    mSdMmcStart,
    mSdDxeFound ? L"YES" : L"NO",
    mSdDxeSup,
    mSdDxeStart
    );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] NonDiscHandles=%d DevPath=%s TypeSdhci=%s CpuArch=%s DrvBindings=%d\r\n",
    (UINT32)mSdNonDiscHandles,
    mSdDevPathOk ? L"YES" : L"NO",
    mSdTypeSdhci ? L"YES" : L"NO",
    mSdCpuArch ? L"YES" : L"NO",
    (UINT32)mSdDriverBindings
    );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] h0 PciIoBefore=%s Conn9=%r PciIoAfter=%s OpenDrv=%r\r\n",
    mSdPciBefore9 ? L"YES" : L"NO",
    mSdConn9,
    mSdPciAfter9 ? L"YES" : L"NO",
    mSdOpenByDriver
  );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] caps=0x%08x ver=0x%04x present=0x%08x clkStable=%s clkCtrl=0x%04x\r\n",
    mSdCaps,
    mSdVer,
    mSdPresent,
    mSdClkStable ? L"YES" : L"NO",
    (UINT32)mSdClkCtrl
    );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] PMIC proto ver=%d vreg=%d (presence only); pins=%08x->%08x CMDDB=%08x/%u ldoc6=%08x aux=%u:%08x ldoc9=%08x aux=%u:%08x PWRCTL=%08x/%08x/%08x pwr=%02x ack=%x\r\n",
    mSdPmicVerFound ? 1 : 0,
    mSdPmicVregFound ? 1 : 0,
    mSdPinsBefore,
    mSdPinsAfter,
    mSdCmdDbMagic,
    mSdCmdDbVersion,
    mSdLdoc6Addr,
    mSdLdoc6AuxLen,
    mSdLdoc6Aux0,
    mSdLdoc9Addr,
    mSdLdoc9AuxLen,
    mSdLdoc9Aux0,
    mSdPwrCtlBefore,
    mSdPwrCtlAfterClear,
    mSdPwrCtlFinal,
    (UINT32)mSdPowerControl,
    mSdPwrAck
    );
  DbyDiagAppend (Line);

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [sd] raw0=%r(0x%08x) raw8=%r(0x%08x) resp=0x%08x\r\n",
    mSdRaw0Status,
    mSdRaw0Int,
    mSdRaw8Status,
    mSdRaw8Int,
    mSdRaw8Resp
    );
  DbyDiagAppend (Line);

  if (mSd9bRan) {
    UnicodeSPrint (
      Line,
      sizeof (Line),
      L"  [sd] 9b Supported=%r Start=%r PciIo(pre=%r post=%r) Attr=%r\r\n",
      mSd9bSupported,
      mSd9bStart,
      mSd9bPciBefore,
      mSd9bPciAfter,
      mSd9bAttr
      );
    DbyDiagAppend (Line);
    if (mSd9bCaps != 0xDEADBEEF) {
      UnicodeSPrint (
        Line,
        sizeof (Line),
        L"  [sd] caps=0x%08x ver=0x%04x\r\n",
        mSd9bCaps,
        mSd9bVer
        );
      DbyDiagAppend (Line);
    }
  } else {
    DbyDiagAppend (L"  [sd] 9b NOT RUN\r\n");
  }

  Proto  = NULL;
  Status = gBS->LocateProtocol (&gEfiSdMmcPassThruProtocolGuid, NULL, &Proto);
  DbyDiagAppend (L"  [sd] PassThru=");
  DbyDiagAppend (EFI_ERROR (Status) ? L"MISSING\r\n" : L"PRESENT\r\n");

  DbyDiagAppend (L"  =====================\r\n");
}

#include "BootGraphics.h"

STATIC
VOID
DrawUiHeader (
  IN CHAR16  *Subtitle
  )
{
  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLUE);
  gST->ConOut->OutputString (gST->ConOut, L"\r\n\r\n  ================================================================\r\n");
  gST->ConOut->OutputString (gST->ConOut, L"       DBY-W09  UEFI  CLOVER-STYLE  BOOT  MANAGER\r\n");
  gST->ConOut->OutputString (gST->ConOut, L"  ================================================================\r\n");
  gST->ConOut->SetAttribute (gST->ConOut, EFI_YELLOW | EFI_BACKGROUND_BLACK);
  gST->ConOut->OutputString (gST->ConOut, L"  BUILD: DBY-W09-SD-R47   |   TF DIAGNOSTIC MODE\r\n");
  gST->ConOut->SetAttribute (gST->ConOut, EFI_LIGHTGRAY | EFI_BACKGROUND_BLACK);
  gST->ConOut->OutputString (gST->ConOut, L"\r\n  ");
  gST->ConOut->OutputString (gST->ConOut, Subtitle);
  gST->ConOut->OutputString (gST->ConOut, L"\r\n\r\n");
  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
}

STATIC
BOOLEAN
WaitForKey (
  OUT EFI_INPUT_KEY  *Key
  );

STATIC
VOID
ShowNotice (
  IN CONST CHAR16  *Text
  );

STATIC
VOID
DrawLogView (
  IN UINTN  LogPage
  )
{
  UINTN   Start;
  UINTN   Pos;
  UINTN   Len;
  UINTN   Lines;
  UINTN   Visible;
  UINTN   PageCount;
  UINTN   Skip;
  CHAR16  Saved;
  CHAR16  Line[160];

  if (BeginFrame ()) {
    LogPages (LogPage, TRUE);
    if (PresentFrame ()) {
      return;
    }
  }

  Lines = 1;
  PageCount = 1;

  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
  gST->ConOut->ClearScreen (gST->ConOut);
  DrawUiHeader (L"DIAGNOSTICS / FILESYSTEM ROOTS");

  if (mDiagLen == 0) {
    gST->ConOut->OutputString (gST->ConOut, L"  No diagnostic output was collected.\r\n");
  } else {
    Lines = 1;
    for (Pos = 0; Pos < mDiagLen; Pos++) {
      if (mDiagText[Pos] == L'\n') {
        Lines++;
      }
    }

    PageCount = (Lines + UI_LOG_LINES - 1) / UI_LOG_LINES;
    if (PageCount == 0) {
      PageCount = 1;
    }

    if (LogPage >= PageCount) {
      LogPage = PageCount - 1;
    }

    Start = 0;
    Skip = LogPage * UI_LOG_LINES;
    for (Pos = 0; (Pos < mDiagLen) && (Skip != 0); Pos++) {
      if (mDiagText[Pos] == L'\n') {
        Start = Pos + 1;
        Skip--;
      }
    }

    Pos = Start;
    Visible = 0;
    while ((Pos < mDiagLen) && (Visible < UI_LOG_LINES)) {
      Len = Pos;
      while ((Len < mDiagLen) && (mDiagText[Len] != L'\n')) {
        Len++;
      }

      Saved = mDiagText[Len];
      mDiagText[Len] = L'\0';
      if ((Len > Pos) && (mDiagText[Pos] != L'\r')) {
        gST->ConOut->OutputString (gST->ConOut, L"  ");
        gST->ConOut->OutputString (gST->ConOut, &mDiagText[Pos]);
        gST->ConOut->OutputString (gST->ConOut, L"\r\n");
      }

      mDiagText[Len] = Saved;
      Pos = Len + 1;
      Visible++;
    }
  }

  gST->ConOut->SetAttribute (gST->ConOut, EFI_BLACK | EFI_BACKGROUND_LIGHTGRAY);
  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"\r\n  Page %d/%d  Volume +/-: page  Power/Enter/ESC: back to menu\r\n",
    (UINT32)(LogPage + 1),
    (UINT32)((Lines + UI_LOG_LINES - 1) / UI_LOG_LINES)
    );
  gST->ConOut->OutputString (gST->ConOut, Line);
  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
}

STATIC
VOID
RunLogView (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  BOOLEAN        GotKey;
  UINTN          Lines;
  UINTN          PageCount;
  UINTN          Page;
  UINTN          Pos;

  Lines = 1;
  for (Pos = 0; Pos < mDiagLen; Pos++) {
    if (mDiagText[Pos] == L'\n') {
      Lines++;
    }
  }

  PageCount = (Lines + UI_LOG_LINES - 1) / UI_LOG_LINES;
  if (PageCount == 0) {
    PageCount = 1;
  }

  if (BeginFrame ()) {
    FreePool (mCanvas);
    mCanvas = NULL;
    PageCount = LogPages (0, FALSE);
  }
  Page = 0;
  for (;;) {
    DrawLogView (Page);
    GotKey = WaitForKey (&Key);
    if (!GotKey) {
      // Keep the user in the boot selector after the bounded idle timeout.
      return;
    }

    if (Key.ScanCode == SCAN_UP) {
      if (Page > 0) {
        Page--;
      }
      continue;
    }

    if (Key.ScanCode == SCAN_DOWN) {
      if (Page + 1 < PageCount) {
        Page++;
      }
      continue;
    }

    if ((Key.ScanCode == SCAN_ESC) ||
        (Key.UnicodeChar == CHAR_BACKSPACE) ||
        (Key.UnicodeChar == CHAR_CARRIAGE_RETURN))
    {
      return;
    }
  }
}

STATIC
VOID
DrawMenu (
  IN UINTN  Selected
  )
{
  UINTN   Index;
  UINTN   Total;
  UINTN   Start;
  UINTN   End;
  CHAR16  Line[160];
  UINTN   Row;
  UINTN   Col;
  UINTN   MaxCols;
  UINTN   MaxRows;
  UINTN   Pad;
  UINTN   RowStep;

  if (GraphicalMenu (Selected)) {
    return;
  }

  Total = TotalItemCount ();
  mMenuPageCount = (Total + UI_MENU_ROWS - 1) / UI_MENU_ROWS;
  if (mMenuPageCount == 0) {
    mMenuPageCount = 1;
  }

  mMenuPage = Selected / UI_MENU_ROWS;

  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
  gST->ConOut->ClearScreen (gST->ConOut);

  DrawUiHeader (L"Select an operating system or utility");

  Start = mMenuPage * UI_MENU_ROWS;
  End = Start + UI_MENU_ROWS;
  if (End > Total) {
    End = Total;
  }

  Row = 8;
  Col = 2;
  RowStep = 3;
  if (!EFI_ERROR (gST->ConOut->QueryMode (gST->ConOut, gST->ConOut->Mode->Mode, &MaxCols, &MaxRows)) &&
      (MaxRows > 14) && (MaxCols > 48))
  {
    Pad = (MaxCols - 48) / 2;
    Col = Pad;
    if (End > Start + 1) {
      RowStep = (MaxRows - 13) / (End - Start - 1);
      if (RowStep < 2) {
        RowStep = 2;
      }
      if (RowStep > 4) {
        RowStep = 4;
      }
    }
  }

  for (Index = Start; Index < End; Index++) {
    if (Index == Selected) {
      gST->ConOut->SetAttribute (gST->ConOut, EFI_BLACK | EFI_BACKGROUND_LIGHTGRAY);
    } else {
      gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
    }

    if (Index < mItemCount) {
      UnicodeSPrint (Line, sizeof (Line), L"[%c] %2d. %-40s\r\n",
                     (Index == Selected) ? L'>' : L' ', (UINT32)(Index + 1), mItems[Index].Label);
    } else if (Index == mItemCount) {
      UnicodeSPrint (Line, sizeof (Line), L"[%c] %2d. %-40s\r\n",
                     (Index == Selected) ? L'>' : L' ', (UINT32)(Index + 1), mFixedLog);
    } else {
      UnicodeSPrint (Line, sizeof (Line), L"[%c] %2d. %-40s\r\n",
                     (Index == Selected) ? L'>' : L' ', (UINT32)(Index + 1), mFixedExit);
    }

    gST->ConOut->SetCursorPosition (gST->ConOut, Col, Row);
    gST->ConOut->OutputString (gST->ConOut, Line);
    Row += RowStep;
  }

  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
  UnicodeSPrint (Line, sizeof (Line), L"\r\n\r\n  Page %d/%d  Volume +/-: move  Power/Enter: boot\r\n",
                 (UINT32)(mMenuPage + 1), (UINT32)mMenuPageCount);
  gST->ConOut->OutputString (gST->ConOut, Line);
  gST->ConOut->OutputString (gST->ConOut, L"  F2: diagnostics / TF directory\r\n");
  //
  // 诊断行：即使一个 *.efi 都没扫到，也能看出系统里到底有没有文件系统
  //   FS handles = 3, opened = 2   → 有分区但没 efi 文件
  //   FS handles = 1, opened = 1   → 只有内部 UFS，TF 卡/U 盘没挂上
  //
  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"  [diag] FS handles = %d, opened = %d, boot files = %d\r\n",
    (UINT32)mFsHandleCount,
    (UINT32)mFsOpenCount,
    (UINT32)mItemCount
    );
  gST->ConOut->OutputString (gST->ConOut, Line);

  UnicodeSPrint (Line, sizeof (Line), L"  R47  %s  %s\r\n", mLastInput, mVolume ? mDirectory : L"Volumes");
  gST->ConOut->OutputString (gST->ConOut, Line);

  gST->ConOut->SetAttribute (gST->ConOut, EFI_DARKGRAY | EFI_BACKGROUND_BLACK);
  gST->ConOut->OutputString (gST->ConOut, L"  F2 opens diagnostics and discovered filesystem roots.\r\n");
  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);

  //
  // SD 栈的拉起（DbyW09ClockProbe）与 SD 摘要已经在 CollectBootItems() 里、
  // 扫 SimpleFileSystem 之前做完了。这里不要再调一次：它会重复写 GCC /
  // 重装 override / 再注册一遍设备，而且此时菜单已经画完，扫描结果也不会刷新。
  //
}

/**
  等待一次按键。返回 TRUE 表示拿到按键，FALSE 表示超时。
 */
// The keypad controller can exist without being connected to ConSplitter.
STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL *mPad;
STATIC EFI_EVENT mPoll;
STATIC KEYPAD_DEVICE_PROTOCOL *mRawPad;
STATIC EFI_INPUT_KEY mPending;

STATIC
VOID
EFIAPI
QueuePadKey (KEYPAD_RETURN_API *Api, EFI_KEY_DATA *Data)
{
  if (mPending.ScanCode == SCAN_NULL && mPending.UnicodeChar == CHAR_NULL) {
    mPending = Data->Key;
  }
}

STATIC
VOID
BindInput (VOID)
{
  EFI_HANDLE *Handles = NULL;
  UINTN Count = 0;
  UINTN Index;
  EFI_INPUT_KEY Discard;

  mPad = NULL;
  mRawPad = NULL;
  ZeroMem (&mPending, sizeof (mPending));
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gKeypadDeviceProtocolGuid, NULL, &Count, &Handles))) {
    for (Index = 0; Index < Count; Index++) {
      gBS->ConnectController (Handles[Index], NULL, NULL, FALSE);
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleTextInProtocolGuid, (VOID **)&mPad))) {
        break;
      }
    }
    FreePool (Handles);
    if (mPad == NULL) {
      gBS->LocateProtocol (&gKeypadDeviceProtocolGuid, NULL, (VOID **)&mRawPad);
    }
  }

  if (mPad != NULL) {
    mPad->Reset (mPad, FALSE);
  } else if (mRawPad != NULL) {
    mRawPad->Reset (mRawPad);
  }

  // Drain the press that opened the application, with a bounded queue flush.
  for (Index = 0; Index < 32; Index++) {
    if ((mPad == NULL || EFI_ERROR (mPad->ReadKeyStroke (mPad, &Discard))) &&
        EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Discard))) {
      break;
    }
  }
  UnicodeSPrint (mLastInput, sizeof (mLastInput), L"%s", mPad ? L"Keypad" : (mRawPad ? L"Raw pad" : L"ConIn"));
}

STATIC
BOOLEAN
WaitForKey (
  OUT EFI_INPUT_KEY *Key
  )
{
  EFI_EVENT Events[3];
  UINTN Count = 0;
  UINTN EventIndex;
  CONST CHAR16 *Source;
  UINTN Poll;
  EFI_STATUS Status;
  STATIC KEYPAD_RETURN_API Api = { QueuePadKey };

  if (mPad != NULL && mPad->WaitForKey != NULL) {
    Events[Count++] = mPad->WaitForKey;
  }
  if (gST->ConIn->WaitForKey != NULL && (Count == 0 || Events[0] != gST->ConIn->WaitForKey)) {
    Events[Count++] = gST->ConIn->WaitForKey;
  }
  if (mPoll != NULL) {
    Events[Count++] = mPoll;
  }
  for (Poll = 0; Poll < KEY_TIMEOUT_SEC * 1000000 / POLL_STALL_US; Poll++) {
    ZeroMem (Key, sizeof (*Key));
    if (mRawPad != NULL) {
      mRawPad->GetKeys (mRawPad, &Api, POLL_STALL_US * 1000ULL);
      *Key = mPending;
      ZeroMem (&mPending, sizeof (mPending));
    }
    Source = L"Raw";
    if (Key->ScanCode == 0 && Key->UnicodeChar == 0) {
      Source = L"Pad";
      Status = mPad != NULL ? mPad->ReadKeyStroke (mPad, Key) : EFI_NOT_READY;
      if (EFI_ERROR (Status)) {
        Source = L"ConIn";
        Status = gST->ConIn->ReadKeyStroke (gST->ConIn, Key);
        if (EFI_ERROR (Status)) {
          ZeroMem (Key, sizeof (*Key));
        }
      }
    }
    if (Key->ScanCode != 0 || Key->UnicodeChar != 0) {
      if (Key->UnicodeChar == CHAR_LINEFEED) {
        Key->UnicodeChar = CHAR_CARRIAGE_RETURN;
      }
      UnicodeSPrint (mLastInput, sizeof (mLastInput), L"%s %02x/%02x",
                     Source,
                     (UINT32)Key->ScanCode, (UINT32)Key->UnicodeChar);
      return TRUE;
    }
    if (mPoll == NULL || EFI_ERROR (gBS->WaitForEvent (Count, Events, &EventIndex))) {
      gBS->Stall (POLL_STALL_US);
    }
  }
  return FALSE;
}

/**
  从文件路径启动一个 EFI。
 */
STATIC
EFI_STATUS
LaunchFileItem (
  IN EFI_HANDLE  AppImageHandle,
  IN UINTN       Index
  )
{
  EFI_STATUS                Status;
  EFI_STATUS                VideoStatus;
  EFI_STATUS                RestoreVideoStatus;
  EFI_DEVICE_PATH_PROTOCOL  *Dp;
  EFI_HANDLE                ImageHandle;
  DBY_PHYFB_INFO            *PhyFb;

  if (Index >= mItemCount) {
    return EFI_INVALID_PARAMETER;
  }

  Dp = FileDevicePath (mItems[Index].FsHandle, mItems[Index].Path);
  if (Dp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  gST->ConOut->EnableCursor (gST->ConOut, TRUE);
  gST->ConOut->ClearScreen (gST->ConOut);
  Print (L"R47  [1] LoadImage  %s\r\n", mItems[Index].Path);
  // This menu runs directly from UnableToBoot, outside BmBoot's OS handoff.
  EfiEventGroupSignal (&gEfiEventPreReadyToBootGuid);
  EfiSignalEventReadyToBoot ();
  ImageHandle = NULL;
  Status = gBS->LoadImage (TRUE, AppImageHandle, Dp, NULL, 0, &ImageHandle);
  FreePool (Dp);
  Print (L"LoadImage returned %r (0x%lx)\r\n", Status, (UINT64)Status);
  if (EFI_ERROR (Status)) {
    if (ImageHandle != NULL) {
      gBS->UnloadImage (ImageHandle);
    }
    return Status;
  }

  EFI_LOADED_IMAGE_PROTOCOL *Loaded;
  EFI_STATUS WatchdogStatus;

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
  if (EFI_ERROR (Status)) {
    Print (L"LoadedImage protocol: %r\r\n", Status);
    gBS->UnloadImage (ImageHandle);
    return Status;
  }

  Print (L"Base %p  Size 0x%lx\r\n", Loaded->ImageBase, Loaded->ImageSize);
  WatchdogStatus = gBS->SetWatchdogTimer (900, 0, 0, NULL);
  Print (L"R47  [2] Watchdog 900s: %r\r\n", WatchdogStatus);
  // Windows and other EFI loaders need GOP to expose the real scanout buffer
  // with native panel geometry across ExitBootServices. The menu's rotated
  // shadow buffer is only valid while this firmware's blit/rotate path runs.
  VideoStatus = gBS->LocateProtocol (&gDbyPhyFbInfoProtocolGuid, NULL, (VOID **)&PhyFb);
  if (!EFI_ERROR (VideoStatus) && (PhyFb->Signature == DBY_PHYFB_SIGNATURE) &&
      (PhyFb->Version == DBY_PHYFB_VERSION) && (PhyFb->SetPhysicalMode != NULL)) {
    VideoStatus = PhyFb->SetPhysicalMode (TRUE);
  }
  Print (L"GOP native scanout handoff: %r\r\n", VideoStatus);
  if (EFI_ERROR (VideoStatus)) {
    Print (L"Physical GOP handoff unavailable; keeping current GOP mode\r\n");
  }
  Print (L"R47  Entering EFI image\r\n");
  Status = gBS->StartImage (ImageHandle, NULL, NULL);
  // A successful EBS transfers control and never returns here. If the child
  // EFI application exits normally, restore the selector's rotated GOP mode.
  RestoreVideoStatus = gBS->LocateProtocol (&gDbyPhyFbInfoProtocolGuid, NULL, (VOID **)&PhyFb);
  if (!EFI_ERROR (RestoreVideoStatus) && (PhyFb->Signature == DBY_PHYFB_SIGNATURE) &&
      (PhyFb->SetPhysicalMode != NULL)) {
    PhyFb->SetPhysicalMode (FALSE);
  }
  if (!EFI_ERROR (WatchdogStatus)) {
    gBS->SetWatchdogTimer (0, 0, 0, NULL);
  }

  // DXE releases applications on exit. A resident driver owns its image.
  gST->ConOut->EnableCursor (gST->ConOut, TRUE);
  Print (L"\r\nR47  [3] StartImage returned %r (0x%lx)\r\n", Status, (UINT64)Status);
  return Status;
}

STATIC
VOID
ShowNotice (
  IN CONST CHAR16  *Text
  )
{
  gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
  gST->ConOut->OutputString (gST->ConOut, L"\r\n  ");
  gST->ConOut->OutputString (gST->ConOut, (CHAR16 *)(UINTN)Text);
  gST->ConOut->OutputString (gST->ConOut, L"\r\n");
  gBS->Stall (3000000);     /* 最多停 3 秒，绝不无限等 */
}

EFI_STATUS
EFIAPI
DbyBootSelectorMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS       Status;
  EFI_INPUT_KEY    Key;
  UINTN            Selected;
  UINTN            Total;
  BOOLEAN          GotKey;

  Selected = 0;

  /* 扫一次。任何失败都只是"没扫到东西"，不会阻塞菜单 */
  gBS->SetWatchdogTimer (0, 0, 0, NULL);
  mItemCount = 0;
  AddNavigation (MenuUp, L"Scanning volumes...");
  DrawMenu (0);
  BindInput ();
  DbyDiagAppend (L"[R47] CollectBootItems begin\r\n");
  CollectBootItems ();
  DbyDiagAppend (L"[R47] CollectBootItems done\r\n");
  mVolume = NULL;
  if (!EFI_ERROR (gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &mPoll))) {
    if (EFI_ERROR (gBS->SetTimer (mPoll, TimerPeriodic, POLL_STALL_US * 10))) {
      gBS->CloseEvent (mPoll);
      mPoll = NULL;
    }
  }

  for (;;) {
    Total = TotalItemCount ();
    DrawMenu (Selected);
    GotKey = WaitForKey (&Key);
    if (!GotKey) {
      continue;
    }
    if (Key.ScanCode == SCAN_ESC || Key.UnicodeChar == CHAR_BACKSPACE) {
      if (mVolume != NULL) {
        OpenBrowserItem (&mItems[0]);
        if (mVolume == NULL) {
          CollectBootItems ();
        }
        Selected = 0;
      }
      continue;
    }

    if (Key.ScanCode == DBY_LOG_SCAN_CODE) {
      RunLogView ();
      continue;
    }

    if (Key.ScanCode == SCAN_UP || Key.ScanCode == SCAN_LEFT) {
      Selected = (Selected == 0) ? Total - 1 : Selected - 1;
      continue;
    }

    if (Key.ScanCode == SCAN_DOWN || Key.ScanCode == SCAN_RIGHT) {
      Selected = (Selected + 1) % Total;
      continue;
    }

    if (Key.UnicodeChar != CHAR_CARRIAGE_RETURN) {
      continue;
    }

    if (Selected == mItemCount) {
      RunLogView ();
    } else if (Selected > mItemCount) {
      if (mPoll != NULL) {
        gBS->CloseEvent (mPoll);
      }
      gST->ConOut->EnableCursor (gST->ConOut, TRUE);
      return EFI_SUCCESS;
    } else if (mItems[Selected].Kind == MenuFile || mItems[Selected].Kind == MenuTooLong) {
      ShowNotice (L"Select an .efi file to boot.");
    } else if (mItems[Selected].Kind != MenuEfi) {
      BOOLEAN NextBatch = mItems[Selected].Kind == MenuNext;
      BOOLEAN Entering = mItems[Selected].Kind == MenuFolder || mItems[Selected].Kind == MenuVolume;
      OpenBrowserItem (&mItems[Selected]);
      if (mVolume == NULL) {
        CollectBootItems ();
      }
      if (NextBatch && mItemCount > 2) {
        Selected = 2;
      } else {
        Selected = Entering && mItemCount > 1 ? 1 : 0;
      }
    } else {
      Status = LaunchFileItem (ImageHandle, Selected);
      ShowNotice (EFI_ERROR (Status) ? L"EFI launch failed. Returning to menu." :
                                      L"EFI returned to the boot menu.");
      gBS->SetWatchdogTimer (0, 0, 0, NULL);
      BindInput ();
      if (mVolume != NULL) {
        BrowseDirectory ();
      } else {
        CollectBootItems ();
      }
      if (Selected >= TotalItemCount ()) {
        Selected = 0;
      }
    }
  }
}
