// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C ARM SMMUv2 stream takeover for OnePlus Pad Pro (OPD2404 / SM8650).
// Ported from yzddmr6/onepluspad-2pro-macos (Stream.cpp + SmmuTakeover.h + SmmuAsid.h)
// to avoid C++ toolchain flags in EDK2 CLANGPDB builds.
#include <Uefi.h>
#include <Library/BaseLib.h>
#include "PadBoardRegisters.h"

typedef struct {
    UINT32      Slot;
    UINT32      Bank;
    UINT32      Pages;
    UINT32      Smr;
    UINT32      S2cr;
    BOOLEAN     Reuse;
    CONST CHAR8 *Error;
} UFS_SMMU_PLAN;

static UINT32 mActiveContext = 0;

static UINT32 SmmuRead32(UINT32 Offset)
{
    return *(volatile UINT32 *)(UINTN)(UFS_SMMU_BASE + Offset);
}

static VOID SmmuWrite32(UINT32 Offset, UINT32 Value)
{
    *(volatile UINT32 *)(UINTN)(UFS_SMMU_BASE + Offset) = Value;
    __asm__ volatile ("dsb sy" ::: "memory");
}

static UINT32 SmmuAsid(UINT32 Bank)
{
    return Bank & 0xffU;
}

static UINT32 SmmuTtbr0Hi(UINT64 TablePhys, UINT32 Bank)
{
    return ((UINT32)(TablePhys >> 32) & 0xffffU) | (SmmuAsid(Bank) << 16);
}

static UINT32 SmmuTtbr1Hi(UINT32 Bank)
{
    return SmmuAsid(Bank) << 16;
}

static UINT32 SmmuAddressBits(UINT32 Code)
{
    switch (Code) {
        case 0: return 32;
        case 1: return 36;
        case 2: return 40;
        case 3: return 42;
        case 4: return 44;
        case 5: return 48;
        default: return 0;
    }
}

static BOOLEAN SmmuAsidInUse(UINT32 Pages, UINT32 Banks, UINT32 SkipBank, UINT32 Asid)
{
    for (UINT32 b = 0; b < Banks; ++b) {
        if (b == SkipBank) continue;
        UINT32 cb = (Pages + b) * 4096U;
        UINT32 sctlr = SmmuRead32(cb);
        UINT32 cbar = SmmuRead32(0x1000U + 4U * b);
        if (!(sctlr & 1U) || !((cbar >> 16) & 3U)) continue;
        UINT32 a = SmmuRead32(cb + 0x24U);
        UINT32 z = SmmuRead32(cb + 0x2cU);
        if ((a >> 16) == Asid || (z >> 16) == Asid) return TRUE;
    }
    return FALSE;
}

static UFS_SMMU_PLAN PlanUfsSmmuBank(UINT16 Stream, UINT64 Dma, UINT64 Bytes, UINT32 BankFromTop)
{
    UFS_SMMU_PLAN p;
    p.Slot  = 0xffffffffU;
    p.Bank  = 0;
    p.Pages = 0;
    p.Smr   = 0;
    p.S2cr  = 0;
    p.Reuse = FALSE;
    p.Error = NULL;

    UINT32 idr0 = SmmuRead32(0x20U);
    UINT32 idr2 = SmmuRead32(0x28U);
    UINT32 count = idr0 & 255U;
    if (!(idr0 & (1U << 30)) || !(idr2 & (1U << 12))) {
        p.Error = "SMMU AArch64 stage 1 unsupported";
        return p;
    }
    for (UINT32 shift = 0; shift <= 8; shift += 4) {
        UINT32 bits = SmmuAddressBits((idr2 >> shift) & 15U);
        if (!bits || !Bytes || Dma >= (1ULL << bits) || Bytes > (1ULL << bits) - Dma) {
            p.Error = "DMA exceeds SMMU address width";
            return p;
        }
    }
    UINT32 idr1 = SmmuRead32(0x24U);
    UINT32 banks = idr1 & 255U;
    p.Pages = 1U << (((idr1 >> 28) & 7U) + 1U);
    if ((idr1 >> 31) || !count || p.Pages > 128U || banks < 2U || banks > 128U ||
        (p.Pages + banks) * 4096U > UFS_SMMU_SIZE) {
        p.Error = "unsupported SMMU geometry";
        return p;
    }
    if (count > 128U) count = 128U;
    if (BankFromTop >= banks - 1U) {
        p.Error = "no free context bank";
        return p;
    }
    p.Bank = banks - 1U - BankFromTop;

    UINT32 matches = 0;
    for (UINT32 i = 0; i < count; ++i) {
        UINT32 smr = SmmuRead32(0x800U + 4U * i);
        if (!(smr & 0x80000000U)) {
            if (!matches) p.Slot = i;
            continue;
        }
        UINT32 s2cr = SmmuRead32(0xc00U + 4U * i);
        UINT32 mask = (smr >> 16) & 0x7fffU;
        BOOLEAN match = (((smr ^ Stream) & 0xffffU & ~mask) == 0);
        BOOLEAN ourBank = (((s2cr >> 16) & 3U) == 0) && ((s2cr & 255U) == p.Bank);
        if (match) {
            ++matches;
            BOOLEAN transferable = (s2cr < banks);
            if (matches > 1U || mask || !transferable) {
                p.Slot = i; p.Smr = smr; p.S2cr = s2cr;
                p.Error = "conflicting UFS stream mapping";
                return p;
            }
            p.Reuse = ourBank; p.Slot = i; p.Smr = smr; p.S2cr = s2cr;
        } else if (ourBank) {
            p.Slot = i; p.Smr = smr; p.S2cr = s2cr;
            p.Error = "reserved context bank already used";
            return p;
        }
    }
    UINT32 sctlr = SmmuRead32((p.Pages + p.Bank) * 4096U);
    if ((sctlr & 1U) || (p.Reuse && (sctlr || SmmuRead32(0x1000U + 4U * p.Bank) != 0x10000U ||
                                     (SmmuRead32(0x1800U + 4U * p.Bank) & ~1U)))) {
        p.Error = "reserved context bank not bypass";
        return p;
    }
    if (p.Slot == 0xffffffffU) {
        p.Error = "no free stream-match group";
        return p;
    }
    if (SmmuAsidInUse(p.Pages, banks, p.Bank, SmmuAsid(p.Bank))) {
        p.Error = "ASID held by active S1 bank";
        return p;
    }
    return p;
}

static BOOLEAN IsRetryableSmmuError(CONST CHAR8 *Err)
{
    if (!Err) return FALSE;
    return AsciiStrCmp(Err, "reserved context bank already used") == 0 ||
           AsciiStrCmp(Err, "reserved context bank not bypass") == 0 ||
           AsciiStrCmp(Err, "conflicting UFS stream mapping") == 0 ||
           AsciiStrCmp(Err, "ASID held by active S1 bank") == 0;
}

static UFS_SMMU_PLAN PlanUfsSmmu(UINT16 Stream, UINT64 Dma, UINT64 Bytes)
{
    UFS_SMMU_PLAN first = PlanUfsSmmuBank(Stream, Dma, Bytes, 0);
    if (!first.Error || !IsRetryableSmmuError(first.Error)) {
        return first;
    }
    for (UINT32 attempt = 1; attempt < 8U; ++attempt) {
        UFS_SMMU_PLAN next = PlanUfsSmmuBank(Stream, Dma, Bytes, attempt);
        if (!next.Error) return next;
        if (!IsRetryableSmmuError(next.Error)) break;
    }
    return first;
}

CONST CHAR8 *UfsReleaseContext(VOID)
{
    if (!mActiveContext) return NULL;
    SmmuWrite32(mActiveContext, 0);
    if (SmmuRead32(mActiveContext) != 0) {
        return "SMMU context disable readback";
    }
    mActiveContext = 0;
    return NULL;
}

CONST CHAR8 *UfsAttachStream(UINT64 *Tables, UINT64 Dma, UINT32 Pages)
{
    UFS_SMMU_PLAN plan = PlanUfsSmmu(PAD_UFS_STREAM_ID, Dma, (UINT64)Pages * 4096ULL);
    if (plan.Error) return plan.Error;

    UINT32 id = SmmuRead32(0x28U);
    UINT32 inputBits = SmmuAddressBits(id & 15U);
    if (inputBits < 32U || inputBits > 39U || Pages > 512U) {
        return "SMMU geometry";
    }

    UINT64 table = (UINT64)(UINTN)Tables;
    Tables[0] = (table + 4096ULL) | 3ULL;
    Tables[1] = Tables[512 + 1] = (table + 8192ULL) | 3ULL;
    Tables[1024] = (table + 12288ULL) | 3ULL;
    for (UINT32 i = 0; i < Pages; ++i) {
        Tables[1536 + i] = (Dma + (UINT64)i * 4096ULL) | 0x743ULL | (3ULL << 53);
    }
    for (UINT32 i = 0; i < 16384U; i += 64U) {
        __asm__ volatile ("dc cvac, %0" :: "r" (table + i) : "memory");
    }
    __asm__ volatile ("dsb sy" ::: "memory");

    UINT32 cb = (plan.Pages + plan.Bank) * 4096U;
    if (!plan.Reuse) SmmuWrite32(cb, 0);
    if (SmmuRead32(cb) != 0) return "SMMU bypass disable readback";
    if (SmmuRead32(0x1800U + 4U * plan.Bank) != 1U) {
        SmmuWrite32(0x1800U + 4U * plan.Bank, 1U);
    }
    if (!plan.Reuse) SmmuWrite32(0x1000U + 4U * plan.Bank, 0x10000U);
    if (SmmuRead32(0x1800U + 4U * plan.Bank) != 1U ||
        SmmuRead32(0x1000U + 4U * plan.Bank) != 0x10000U ||
        SmmuRead32(cb) != 0) {
        return "SMMU VA64 bypass readback";
    }

    SmmuWrite32(cb + 0x10U, ((id >> 4) & 7U) | (7U << 15));
    SmmuWrite32(cb + 0x20U, (UINT32)table);
    SmmuWrite32(cb + 0x24U, SmmuTtbr0Hi(table, plan.Bank));
    SmmuWrite32(cb + 0x28U, 0);
    SmmuWrite32(cb + 0x2cU, SmmuTtbr1Hi(plan.Bank));
    SmmuWrite32(cb + 0x30U, (64U - inputBits) | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23));
    SmmuWrite32(cb + 0x34U, 0);
    SmmuWrite32(cb + 0x38U, 0x0444ffU);
    SmmuWrite32(cb + 0x3cU, 0);
    SmmuWrite32(cb + 0x58U, SmmuRead32(cb + 0x58U));
    SmmuWrite32(cb + 0x618U, ~0U);
    SmmuWrite32(cb + 0x7f0U, ~0U);

    UINT32 attempts = 100000U;
    while ((SmmuRead32(cb + 0x7f4U) & 1U) && --attempts) {}
    if (!attempts) return "SMMU TLB sync";

    SmmuWrite32(cb, 0x67U);
    mActiveContext = cb;
    if (SmmuRead32(cb) != 0x67U) return "SMMU table enable";

    if (!plan.Reuse) {
        SmmuWrite32(0xc00U + 4U * plan.Slot, plan.Bank);
        if (SmmuRead32(0xc00U + 4U * plan.Slot) != plan.Bank) {
            return "SMMU stream context readback";
        }
        if (!plan.Smr) {
            SmmuWrite32(0x800U + 4U * plan.Slot, 0x80000000U | PAD_UFS_STREAM_ID);
        }
    }
    if (SmmuRead32(0x800U + 4U * plan.Slot) != (0x80000000U | PAD_UFS_STREAM_ID) ||
        SmmuRead32(0xc00U + 4U * plan.Slot) != plan.Bank) {
        return "SMMU stream mapping readback";
    }
    return NULL;
}
