// SPDX-License-Identifier: BSD-2-Clause-Patent
// Draw a centered 800 x 480 layout at the current GOP mode.
#include <Protocol/GraphicsOutput.h>
#include "MenuFont.h"

#define UI_INK    0xF3FAFF
#define UI_MUTED  0xA2BBD2
#define UI_ACCENT 0x63E6CE
#define UI_PANEL  0x162D43
#define UI_BG     0x091727
#define LOG_ROWS  9
#define LOG_COLS  41

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL *mGop;
STATIC UINT32 *mCanvas;
STATIC UINTN mScale;
STATIC CONST UINT64 mGlyphs[] = GLYPH_FONT;

STATIC
BOOLEAN
BeginFrame (VOID)
{
  UINTN Width;
  UINTN Height;

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop)) ||
      mGop->Mode == NULL || mGop->Mode->Info == NULL || mGop->Blt == NULL) {
    return FALSE;
  }

  Width = mGop->Mode->Info->HorizontalResolution;
  Height = mGop->Mode->Info->VerticalResolution;
  mScale = MIN (4, MIN (Width / 800, Height / 480));
  if (mScale == 0) {
    return FALSE;
  }

  mCanvas = AllocatePool (800 * 480 * mScale * mScale * sizeof (UINT32));
  if (mCanvas == NULL) {
    return FALSE;
  }

  SetMem32 (mCanvas, 800 * 480 * mScale * mScale * sizeof (UINT32), UI_BG);
  return TRUE;
}

STATIC
BOOLEAN
PresentFrame (VOID)
{
  EFI_STATUS Status;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL Background = { 0x27, 0x17, 0x09, 0 };
  UINTN Width = mGop->Mode->Info->HorizontalResolution;
  UINTN Height = mGop->Mode->Info->VerticalResolution;

  UINTN Left = (Width - 800 * mScale) / 2;
  UINTN Top = (Height - 480 * mScale) / 2;

  gST->ConOut->EnableCursor (gST->ConOut, FALSE);
  // Only fill the margins. The new frame replaces the live menu in one blit.
  if (Top > 0) {
    mGop->Blt (mGop, &Background, EfiBltVideoFill, 0, 0, 0, 0, Width, Top, 0);
    mGop->Blt (mGop, &Background, EfiBltVideoFill, 0, 0, 0, Top + 480 * mScale,
               Width, Height - Top - 480 * mScale, 0);
  }
  if (Left > 0) {
    mGop->Blt (mGop, &Background, EfiBltVideoFill, 0, 0, 0, Top, Left, 480 * mScale, 0);
    mGop->Blt (mGop, &Background, EfiBltVideoFill, 0, 0, Left + 800 * mScale, Top,
               Width - Left - 800 * mScale, 480 * mScale, 0);
  }
  Status = mGop->Blt (mGop, (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)mCanvas,
                      EfiBltBufferToVideo, 0, 0, Left, Top, 800 * mScale, 480 * mScale, 0);

  FreePool (mCanvas);
  mCanvas = NULL;
  return !EFI_ERROR (Status);
}

STATIC
VOID
Box (UINTN X, UINTN Y, UINTN W, UINTN H, UINT32 Color)
{
  UINTN Row;
  if (X >= 800 || Y >= 480) {
    return;
  }

  W = MIN (W, 800 - X);
  H = MIN (H, 480 - Y);
  for (Row = 0; Row < H * mScale; Row++) {
    SetMem32 (&mCanvas[((Y * mScale + Row) * 800 + X) * mScale], W * mScale * sizeof (UINT32), Color);
  }
}

STATIC
VOID
Panel (UINTN X, UINTN Y, UINTN W, UINTN H, UINT32 Color)
{
  UINTN Row;
  for (Row = 0; Row < 10; Row++) {
    STATIC CONST UINT8 Insets[] = { 7, 5, 4, 3, 2, 1, 1, 0, 0, 0 };
    UINTN Inset = Insets[Row];
    Box (X + Inset, Y + Row, W - 2 * Inset, 1, Color);
    Box (X + Inset, Y + H - 1 - Row, W - 2 * Inset, 1, Color);
  }
  Box (X, Y + 10, W, H - 20, Color);
}

STATIC
VOID
Caption (UINTN X, UINTN Y, CONST CHAR16 *Str, UINTN Limit, UINTN Size, UINT32 Color)
{
  UINTN I;
  UINTN Row;
  UINTN Bit;
  UINT64 Glyph;
  UINT32 Bits;

  for (I = 0; I < Limit && Str[I] != 0; I++) {
    Glyph = mGlyphs[(Str[I] >= 32 && Str[I] <= 126) ? Str[I] - 32 : '?' - 32];
    for (Row = 0; Row < 12; Row++) {
      Bits = (UINT32)((Row < 6) ? Glyph >> 32 : Glyph) >> (5 * (Row % 6));
      for (Bit = 0; Bit < 5; Bit++) {
        if (Bits & (1U << Bit)) {
          Box (X + Bit * Size, Y + Row * Size, Size, Size, Color);
        }
      }
    }
    X += 6 * Size;
  }
}

STATIC
VOID
CenterText (UINTN X, UINTN Y, CONST CHAR16 *Str, UINTN Limit, UINTN Size, UINT32 Color)
{
  UINTN Count = MIN (StrLen (Str), Limit);
  Caption (X - Count * 3 * Size, Y, Str, Count, Size, Color);
}

STATIC
VOID
DrawTile (UINTN X, UINTN Index, BOOLEAN Active)
{
  UINT32 Ink = Active ? UI_ACCENT : UI_MUTED;
  UINTN Row;
  CONST CHAR16 *Name;
  CHAR16 ShortName[12];

  MENU_KIND Kind = Index < mItemCount ? mItems[Index].Kind : MenuFile;
  UINT32 Fill = Active ? 0x184353 : UI_PANEL;

  if (Active) {
    Panel (X - 121, 103, 242, 145, UI_ACCENT);
  }
  Panel (X - 118, 106, 236, 139, Fill);
  if (Index < mItemCount) {
    Name = mItems[Index].Label;
    if (Kind == MenuFolder || Kind == MenuUp) {
      Panel (X - 39, 122, 41, 30, Ink);
      Panel (X - 39, 132, 78, 50, Ink);
      Box (X - 32, 142, 64, 32, Fill);
      if (Kind == MenuUp) {
        CenterText (X, 145, L"..", 2, 2, Ink);
      }
    } else if (Kind == MenuVolume) {
      Panel (X - 43, 123, 86, 59, Ink);
      Box (X - 36, 159, 72, 14, UI_BG);
      Box (X + 22, 163, 6, 6, Ink);
    } else if (Kind == MenuNext || Kind == MenuPrev) {
      CenterText (X, 131, Kind == MenuNext ? L">>" : L"<<", 2, 4, Ink);
    } else {
      Panel (X - 40, 122, 80, 62, Ink);
      CenterText (X, 135, Kind == MenuEfi ? L"EFI" : L"FILE", 4, 3, UI_BG);
    }
    if (StrLen (Name) > 12) {
      CopyMem (ShortName, Name, 8 * sizeof (CHAR16));
      CopyMem (ShortName + 8, L"...", 4 * sizeof (CHAR16));
      Name = ShortName;
    }
  } else if (Index == mItemCount) {
    Name = L"Logs";
    Panel (X - 34, 119, 68, 64, Ink);
    for (Row = 0; Row < 4; Row++) {
      Box (X - 23, 130 + 12 * Row, Row == 3 ? 26 : 46, 5, UI_BG);
    }
  } else {
    Name = L"Exit";
    CenterText (X, 132, L"->", 2, 4, Ink);
  }
  CenterText (X, 193, Name, 12, 3, Active ? UI_INK : UI_MUTED);
}

STATIC
BOOLEAN
GraphicalMenu (UINTN Selected)
{
  CHAR16 Line[96];
  UINTN Start = Selected / UI_MENU_ROWS * UI_MENU_ROWS;
  UINTN Count = MIN (TotalItemCount () - Start, UI_MENU_ROWS);
  UINTN Index;
  CONST CHAR16 *Detail;
  UINTN Length;
  UINTN TextSize;
  UINTN Cols;
  UINTN Rows;

  if (!BeginFrame ()) {
    return FALSE;
  }
  Caption (26, 8, L"DBY-W09  R47", 12, 3, UI_INK);
  UnicodeSPrint (Line, sizeof (Line), L"%s  %u/%u", mLastInput, (UINT32)(Selected + 1), (UINT32)TotalItemCount ());
  Caption (774 - MIN (StrLen (Line), 27) * 18, 8, Line, 27, 3, UI_ACCENT);
  Box (28, 50, 744, 1, 0x305064);
  if (mVolume == NULL) {
    UnicodeSPrint (Line, sizeof (Line), L"%u volumes   %u EFI shortcuts",
                   (UINT32)mFsOpenCount, (UINT32)(mItemCount - mFsOpenCount));
  } else if (EFI_ERROR (mReadStatus)) {
    UnicodeSPrint (Line, sizeof (Line), L"Read error: %r", mReadStatus);
  } else {
    UnicodeSPrint (Line, sizeof (Line), L"%s  %s", mVolumeName,
                   mItemCount == 1 ? L"Empty folder" : L"File browser");
  }
  CenterText (400, 57, Line, 41, 3, UI_MUTED);
  for (Index = 0; Index < Count; Index++) {
    DrawTile (400 + 252 * Index - 126 * (Count - 1), Start + Index, Start + Index == Selected);
  }

  Detail = Selected < mItemCount ? mItems[Selected].Path :
           (Selected == mItemCount ? L"Storage and boot diagnostics" : L"Return to firmware");
  if (mVolume != NULL && (mItems[Selected].Kind == MenuUp ||
      mItems[Selected].Kind == MenuNext || mItems[Selected].Kind == MenuPrev)) {
    Detail = mDirectory[0] == 0 ? L"\\" : mDirectory;
  }
  Length = StrLen (Detail);
  TextSize = Length <= 124 ? 4 : (Length <= 164 ? 3 : 2);
  Cols = 744 / (6 * TextSize);
  if (Length > 5 * Cols && TextSize == 2) {
    Detail += Length - 5 * Cols;
    Length = 5 * Cols;
  }
  Rows = MAX (1, (Length + Cols - 1) / Cols);
  for (Index = 0; Index < Length; Index += Cols) {
    CenterText (400, 330 - Rows * 6 * TextSize + (Index / Cols) * 12 * TextSize,
                Detail + Index, Cols, TextSize, UI_INK);
  }
  Box (28, 421, 744, 1, 0x305064);
  CenterText (400, 432, L"Vol +/-  Move    Power  Open    F2  Logs", 41, 3, UI_ACCENT);
  return PresentFrame ();
}

// Count and draw with the same wrapping rules so page boundaries agree.
STATIC
UINTN
LogPages (UINTN Page, BOOLEAN Draw)
{
  UINTN Pos = 0;
  UINTN Row = 0;
  UINTN Start;
  CHAR16 Line[80];

  while (Pos < mDiagLen) {
    Start = Pos;
    while (Pos < mDiagLen && Pos - Start < LOG_COLS && mDiagText[Pos] != L'\n' && mDiagText[Pos] != L'\r') {
      Pos++;
    }
    if (Draw && Row / LOG_ROWS == Page) {
      Caption (28, 55 + 40 * (Row % LOG_ROWS), &mDiagText[Start], Pos - Start, 3, UI_INK);
    }
    if (Pos < mDiagLen && mDiagText[Pos] == L'\r') {
      Pos++;
    }
    if (Pos < mDiagLen && mDiagText[Pos] == L'\n') {
      Pos++;
    }
    Row++;
  }

  UINTN Pages = MAX (1, (Row + LOG_ROWS - 1) / LOG_ROWS);
  if (Draw) {
    UnicodeSPrint (Line, sizeof (Line), L"R47  /  Diagnostics    Page %u / %u",
                   (UINT32)(Page + 1), (UINT32)Pages);
    Caption (28, 6, Line, 41, 3, UI_ACCENT);
    Box (28, 49, 744, 1, 0x305064);
    CenterText (400, 433, L"Volume +/-  Page       Power  Back", 41, 3, UI_ACCENT);
  }
  return Pages;
}
