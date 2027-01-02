// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

struct mailbox {
  UINT32 Unused;
};

static inline UINT64 pad_counter(VOID)
{
  return GetPerformanceCounter();
}

static inline UINT64 pad_frequency(VOID)
{
  UINT64 Freq = GetPerformanceCounterProperties(NULL, NULL);
  return Freq ? Freq : 19200000ULL;
}

static inline VOID checkpoint(struct mailbox *Box, CONST CHAR8 *Text)
{
  CHAR16 Wide[160];
  UINTN  Index = 0;
  (VOID)Box;
  if (!Text) {
    return;
  }
  DEBUG((DEBUG_INFO, "[PadUfsEsp] %a", Text));
  if (gST != NULL && gST->ConOut != NULL) {
    while (Text[Index] != '\0' && Index < 158) {
      if (Text[Index] == '\n') {
        Wide[Index++] = L'\r';
        if (Index >= 158) break;
        Wide[Index++] = L'\n';
      } else {
        Wide[Index] = (CHAR16)Text[Index];
        ++Index;
      }
    }
    Wide[Index] = L'\0';
    gST->ConOut->OutputString(gST->ConOut, Wide);
  }
}

static inline VOID pad_log_hex(struct mailbox *Box, CONST CHAR8 *Label, UINT64 Value)
{
  CHAR8 Buf[128];
  AsciiSPrint(Buf, sizeof(Buf), "%a=0x%Lx\n", Label, Value);
  checkpoint(Box, Buf);
}
