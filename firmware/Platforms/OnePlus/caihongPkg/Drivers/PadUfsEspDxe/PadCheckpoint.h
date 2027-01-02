// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

struct mailbox {
  UINT32 Unused;
};

static inline UINT64 pad_counter(VOID)
{
  UINT64 Val;
  __asm__ volatile ("mrs %0, cntpct_el0" : "=r" (Val));
  return Val;
}

static inline UINT64 pad_frequency(VOID)
{
  UINT64 Freq;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (Freq));
  return Freq ? Freq : 19200000ULL;
}

static inline VOID checkpoint(struct mailbox *Box, CONST CHAR8 *Text)
{
  CHAR16 Wide[160];
  UINTN  Index = 0;
  UINTN  Out = 0;
  (VOID)Box;
  if (!Text) {
    return;
  }
  DEBUG((DEBUG_INFO, "[PadUfsEsp] %a", Text));
  if (gST != NULL && gST->ConOut != NULL) {
    while (Text[Index] != '\0' && Out < 157) {
      if (Text[Index] == '\n') {
        Wide[Out++] = L'\r';
        Wide[Out++] = L'\n';
      } else {
        Wide[Out++] = (CHAR16)Text[Index];
      }
      ++Index;
    }
    Wide[Out] = L'\0';
    gST->ConOut->OutputString(gST->ConOut, Wide);
  }
}

static inline VOID pad_log_hex(struct mailbox *Box, CONST CHAR8 *Label, UINT64 Value)
{
  CHAR8 Buf[128];
  AsciiSPrint(Buf, sizeof(Buf), "%a=0x%Lx\n", Label, Value);
  checkpoint(Box, Buf);
}
