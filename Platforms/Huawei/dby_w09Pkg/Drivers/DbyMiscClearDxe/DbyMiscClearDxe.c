/** @file
  DbyMiscClearDxe —— 清除 misc 分区里的 Android bootloader message。

  【为什么需要】
  `fastboot reboot recovery` 会让华为 ABL 往 misc 分区写入 "boot-recovery"
  指令。Android 的 recovery 启动后会自己清掉它；但 UEFI 不认这套
  bootloader_message 协议，永远不清，于是之后每次开机 ABL 都读到
  「去 recovery」，就会一直加载 recovery 分区（里面现在是 UEFI），
  表现为「开机永远进 UEFI，退不出去」。

  本驱动在 UEFI 启动时把该指令清掉，使重启后能正常回 HarmonyOS。

  【安全边界 —— 严格遵守】
  * 只访问 **misc** 分区（GPT 分区名精确等于 "misc"），其他分区一概不碰。
  * 只在命令字确实是已知的 Android 启动指令时才写入；否则一个字节都不写。
  * 只清 byte 0 起的 2048 字节（bootloader_message 结构），不碰分区其余内容。
  * 无论成功失败，入口点一律返回 EFI_SUCCESS —— 绝不能因为它挡住系统启动。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/PartitionInfo.h>

/* Android bootloader_message：command[32] 位于偏移 0；整个结构 2048 字节 */
#define MISC_CLEAR_SIZE  2048U

/*
 * 真正的 Android misc 分区只有 1MB~2MB。用 16MB 作为硬上限：
 * 即使 GPT 里存在另一个同名但体积很大的分区，也一律不碰。
 */
#define MISC_MAX_SIZE    (16ULL * 1024ULL * 1024ULL)
#define MISC_CMD_OFFSET  0U

/* 可能出现在 misc 里的已知启动指令（前缀匹配） */
STATIC CONST CHAR8 *mKnownCommands[] = {
  "boot-recovery",
  "bootonce-bootloader",
  "boot-fastboot",
  "bootongolden",
};

STATIC
BOOLEAN
IsKnownBootCommand (
  IN CONST CHAR8  *Cmd
  )
{
  UINTN  Index;
  UINTN  Len;

  for (Index = 0; Index < ARRAY_SIZE (mKnownCommands); Index++) {
    Len = AsciiStrLen (mKnownCommands[Index]);
    if (AsciiStrnCmp (Cmd, mKnownCommands[Index], Len) == 0) {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
EFI_STATUS
ClearMiscOnThisHandle (
  IN EFI_BLOCK_IO_PROTOCOL  *BlockIo
  )
{
  EFI_STATUS  Status;
  UINT8       *Buffer;
  UINTN       ReadSize;
  UINT64      PartitionBytes;
  BOOLEAN     HasKnown;

  if (BlockIo->Media == NULL) {
    return EFI_NOT_READY;
  }

  if (BlockIo->Media->ReadOnly || !BlockIo->Media->MediaPresent) {
    return EFI_ACCESS_DENIED;
  }

  /*
   * 体积门槛：真正的 misc 分区只有 1MB~2MB。
   * 名字叫 misc 却明显超出这个量级的，不可能是我们要找的那个，
   * 直接放弃 —— 不读、更不写。
   */
  PartitionBytes = (BlockIo->Media->LastBlock + 1) * BlockIo->Media->BlockSize;
  if (PartitionBytes > MISC_MAX_SIZE) {
    DEBUG ((
      DEBUG_WARN,
      "DbyMiscClear: partition named 'misc' is far larger than a real misc, skipped\n"
      ));
    return EFI_UNSUPPORTED;
  }

  if (PartitionBytes < MISC_CLEAR_SIZE) {
    DEBUG ((
      DEBUG_WARN,
      "DbyMiscClear: partition named 'misc' is too small, skipped\n"
      ));
    return EFI_UNSUPPORTED;
  }

  ReadSize = (UINTN)BlockIo->Media->BlockSize;
  if (ReadSize == 0) {
    return EFI_NOT_READY;
  }

  /*
   * BlockIo 要求读写长度必须是 BlockSize 的整数倍。
   * 取「至少能覆盖 bootloader_message 的最小整块数」：
   *   BlockSize=4096 -> ReadSize=4096
   *   BlockSize= 512 -> ReadSize=2048
   */
  ReadSize = ((MISC_CLEAR_SIZE + ReadSize - 1) / ReadSize) * ReadSize;

  Buffer = AllocateZeroPool (ReadSize);
  if (Buffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      0,
                      ReadSize,
                      Buffer
                      );
  if (EFI_ERROR (Status)) {
    FreePool (Buffer);
    return Status;
  }

  HasKnown = IsKnownBootCommand ((CONST CHAR8 *)Buffer + MISC_CMD_OFFSET);
  if (!HasKnown) {
    /* 没有已知指令 —— 不是我们该管的事，原样不动 */
    DEBUG ((
      DEBUG_INFO,
      "DbyMiscClear: misc has no known boot command, left untouched\n"
      ));
    FreePool (Buffer);
    return EFI_SUCCESS;
  }

  DEBUG ((
    DEBUG_ERROR,
    "DbyMiscClear: found command '%a' in misc, clearing\n",
    (CONST CHAR8 *)Buffer + MISC_CMD_OFFSET
    ));

  ZeroMem (Buffer, ReadSize);

  Status = BlockIo->WriteBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      0,
                      ReadSize,
                      Buffer
                      );
  if (!EFI_ERROR (Status) && (BlockIo->FlushBlocks != NULL)) {
    BlockIo->FlushBlocks (BlockIo);
  }

  FreePool (Buffer);
  return Status;
}

EFI_STATUS
EFIAPI
DbyMiscClearDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                   Status;
  EFI_HANDLE                   *Handles;
  UINTN                        HandleCount;
  UINTN                        Index;
  EFI_BLOCK_IO_PROTOCOL        *BlockIo;
  EFI_PARTITION_INFO_PROTOCOL  *PartInfo;
  BOOLEAN                      DidSomething;

  DidSomething = FALSE;
  Handles      = NULL;
  HandleCount  = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiBlockIoProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return EFI_SUCCESS;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiPartitionInfoProtocolGuid,
                    (VOID **)&PartInfo
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (PartInfo->Type != PARTITION_TYPE_GPT) {
      continue;
    }

    /* 只认名字精确为 "misc" 的 GPT 分区 */
    if (StrCmp (PartInfo->Info.Gpt.PartitionName, L"misc") != 0) {
      continue;
    }

    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiBlockIoProtocolGuid,
                    (VOID **)&BlockIo
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = ClearMiscOnThisHandle (BlockIo);
    if (!EFI_ERROR (Status)) {
      DidSomething = TRUE;
    } else {
      DEBUG ((
        DEBUG_ERROR,
        "DbyMiscClear: clearing misc failed - %r\n",
        Status
        ));
    }
  }

  FreePool (Handles);

  if (!DidSomething) {
    DEBUG ((DEBUG_INFO, "DbyMiscClear: nothing to do\n"));
  }

  /* 无论如何都成功返回，绝不阻塞启动 */
  return EFI_SUCCESS;
}
