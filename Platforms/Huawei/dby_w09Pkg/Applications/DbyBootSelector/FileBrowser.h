// SPDX-License-Identifier: BSD-2-Clause-Patent
// Browser state contains only paths and handles. Close every file before StartImage.
STATIC EFI_HANDLE mVolume;
STATIC CHAR16 mDirectory[MAX_PATH_LEN];
STATIC UINTN mOffset;
STATIC UINTN mParentOffset[MAX_PATH_LEN / 2];
STATIC UINTN mDepth;
STATIC CHAR16 mVolumeName[80];
STATIC EFI_STATUS mReadStatus;
STATIC CHAR16 mLastInput[36] = L"Waiting for key";

STATIC
VOID
AddVolume (EFI_HANDLE Handle, EFI_FILE_PROTOCOL *Root, UINTN Number)
{
  DBY_BOOT_ITEM *Item = &mItems[mItemCount++];
  EFI_FILE_SYSTEM_INFO *Info;
  UINTN Size = SIZE_OF_EFI_FILE_SYSTEM_INFO + 512;

  Item->FsHandle = Handle;
  Item->Kind = MenuVolume;
  UnicodeSPrint (Item->Label, sizeof (Item->Label), L"FS%u", (UINT32)Number);
  Info = AllocateZeroPool (Size);
  if (Info != NULL && !EFI_ERROR (Root->GetInfo (Root, &gEfiFileSystemInfoGuid, &Size, Info))) {
    UnicodeSPrint (Item->Path, sizeof (Item->Path), L"FS%u  %s  %u MB",
                   (UINT32)Number, Info->VolumeLabel, (UINT32)(Info->VolumeSize >> 20));
  } else {
    DbyCopyStr (Item->Path, Item->Label);
  }
  if (Info != NULL) {
    FreePool (Info);
  }
}

STATIC
VOID
AddNavigation (MENU_KIND Kind, CONST CHAR16 *Label)
{
  DBY_BOOT_ITEM *Item = &mItems[mItemCount++];
  Item->Kind = Kind;
  DbyCopyStr (Item->Label, Label);
  DbyCopyStr (Item->Path, Label);
}

STATIC
VOID
BrowseDirectory (VOID)
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL *Root = NULL;
  EFI_FILE_PROTOCOL *Dir = NULL;
  EFI_FILE_INFO *Info;
  EFI_STATUS Status;
  UINTN Size;
  UINTN Skipped = 0;
  UINTN Shown = 0;
  UINTN Prefix = StrLen (mDirectory);

  mItemCount = 0;

  AddNavigation (MenuUp, mDepth == 0 ? L"Volumes" : L"..");
  if (mOffset > 0) {
    AddNavigation (MenuPrev, L"Previous");
  }

  Status = gBS->HandleProtocol (mVolume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (!EFI_ERROR (Status)) {
    Status = Fs->OpenVolume (Fs, &Root);
  }
  if (EFI_ERROR (Status)) {
    mReadStatus = Status;
    return;
  }
  Dir = Root;
  if (Prefix != 0) {
    Status = Root->Open (Root, &Dir, mDirectory, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR (Status)) {
      Root->Close (Root);
      mReadStatus = Status;
      return;
    }
  }
  Info = AllocatePool (DIR_BUF_SIZE);
  if (Info == NULL) {
    Status = EFI_OUT_OF_RESOURCES;
  } else {
    for (;;) {
      Size = DIR_BUF_SIZE;
      Status = Dir->Read (Dir, &Size, Info);
      if (EFI_ERROR (Status) || Size == 0) {
        break;
      }
      if (Size < SIZE_OF_EFI_FILE_INFO + sizeof (CHAR16) || Size > DIR_BUF_SIZE ||
          Info->FileName[(Size - SIZE_OF_EFI_FILE_INFO) / sizeof (CHAR16) - 1] != 0) {
        Status = EFI_VOLUME_CORRUPTED;
        break;
      }
      if (IsDotEntry (Info->FileName) || Info->FileName[0] == 0) {
        continue;
      }
      if (Skipped < mOffset) {
        Skipped++;
        continue;
      }
      if (Shown == BROWSER_BATCH) {
        AddNavigation (MenuNext, L"More");

        break;
      }
      DBY_BOOT_ITEM *Item = &mItems[mItemCount++];
      Item->FsHandle = mVolume;
      Item->Kind = (Info->Attribute & EFI_FILE_DIRECTORY) ? MenuFolder :
                   (IsEfiFileName (Info->FileName) ? MenuEfi : MenuFile);
      UnicodeSPrint (Item->Label, sizeof (Item->Label), L"%s", Info->FileName);
      if (Prefix + 2 + StrLen (Info->FileName) > MAX_PATH_LEN) {
        Item->Kind = MenuTooLong;
        UnicodeSPrint (Item->Path, sizeof (Item->Path), L"Path too long: %s", Item->Label);
      } else {
        DbyCopyStr (Item->Path, mDirectory);
        DbyCatStr (Item->Path, L"\\");
        DbyCatStr (Item->Path, Info->FileName);
      }
      Shown++;
    }
    FreePool (Info);
  }
  if (Dir != Root) {
    Dir->Close (Dir);
  }
  Root->Close (Root);
  mReadStatus = Status;
}

STATIC
VOID
OpenBrowserItem (DBY_BOOT_ITEM *Item)
{
  UINTN Len;
  switch (Item->Kind) {
    case MenuVolume:
      mVolume = Item->FsHandle;
      UnicodeSPrint (mVolumeName, sizeof (mVolumeName), L"%s", Item->Label);
      mDepth = 0;
      mOffset = 0;
      mDirectory[0] = 0;
      break;
    case MenuFolder:
      mParentOffset[mDepth++] = mOffset;
      mOffset = 0;
      DbyCopyStr (mDirectory, Item->Path);
      break;
    case MenuUp:
      if (mDepth == 0) {
        mVolume = NULL;
        mOffset = 0;
        return;
      }
      Len = StrLen (mDirectory);
      while (Len > 0 && mDirectory[Len - 1] != L'\\') {
        Len--;
      }
      mDirectory[Len == 0 ? 0 : Len - 1] = 0;
      mOffset = mParentOffset[--mDepth];
      break;
    case MenuPrev:
      mOffset -= BROWSER_BATCH;
      break;
    case MenuNext:
      mOffset += BROWSER_BATCH;
      break;
    default:
      return;
  }
  BrowseDirectory ();
}
