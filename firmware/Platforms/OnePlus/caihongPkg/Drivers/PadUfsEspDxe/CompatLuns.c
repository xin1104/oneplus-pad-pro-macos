// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualcomm UFS compatibility stubs & strictly read-only multi-LUN exporter for OPD2404.
//   - UFS_LU0 + EFI_MEM_CARDINFO_PROTOCOL stub (GetBootLU -> 1): prevents stock
//     OplusProject NULL deref at RVA 0x1E1C while returning EFI_UNSUPPORTED for GetCardInfo.
//   - Whole-LUN read-only BlockIo handles for LUN 1..5 with exact Qualcomm UFS LU GUIDs:
//     delegates GPT parsing to stock PartitionDxe so OplusProject, TzDxeLA, and PILDxe
//     receive genuine PartitionRecord / PartitionTypeGUID protocols.
//   - ReadyToBoot reconnect: binds Fat (APRIORI[39], loaded after UFSDxe[38]) to modem_a
//     and unixnu-boot so PadProbeResetDxe::StartChargerAdsp() boots FULL_ADSP (rc=0x0).
// LUN0 stays strictly isolated to unixnu-boot (RO) and macos_nvram (RW) in EspVolume.c.
#include "CompatLuns.h"
#include "Transport.h"
#include <Library/BaseMemoryLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/PartitionInfo.h>

static EFI_GUID mEfiMemCardInfoProtocolGuid = {
    0x85c1f7d2, 0xbce6, 0x4f31, { 0x8f, 0x4d, 0xd3, 0x7e, 0x03, 0xd0, 0x5e, 0xaa }
};

static CONST EFI_GUID mUfsLunGuids[6] = {
    { 0x860845c1, 0xbe09, 0x4355, { 0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a } }, /* LU0 */
    { 0x8d90d477, 0x39a3, 0x4a38, { 0xab, 0x9e, 0x58, 0x6f, 0xf6, 0x9e, 0xd0, 0x51 } }, /* LU1 */
    { 0xedf85868, 0x87ec, 0x4f77, { 0x9c, 0xda, 0x5f, 0x10, 0xdf, 0x2f, 0xe6, 0x01 } }, /* LU2 */
    { 0x1ae69024, 0x8aeb, 0x4df8, { 0xbc, 0x98, 0x00, 0x32, 0xdb, 0xdf, 0x50, 0x24 } }, /* LU3 */
    { 0xd33f1985, 0xf107, 0x4a85, { 0xbe, 0x38, 0x68, 0xdc, 0x7a, 0xd3, 0x2c, 0xea } }, /* LU4 */
    { 0x4ba1d05f, 0x088e, 0x483f, { 0xa9, 0x7e, 0xb1, 0x9b, 0x9c, 0xcf, 0x59, 0xb0 } }, /* LU5 */
};

typedef struct {
    UINT64 Revision;
    EFI_STATUS (EFIAPI *GetCardInfo)(VOID *This, VOID *CardInfoData);
    EFI_STATUS (EFIAPI *GetBootLU)(VOID *This, UINT32 *BootLU);
} QCOM_MEM_CARDINFO_PROTOCOL;

static EFI_STATUS EFIAPI StubGetCardInfo(VOID *This, VOID *CardInfoData)
{
    (VOID)This;
    (VOID)CardInfoData;
    return EFI_UNSUPPORTED;
}

static EFI_STATUS EFIAPI StubGetBootLU(VOID *This, UINT32 *BootLU)
{
    (VOID)This;
    if (BootLU == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    *BootLU = 1U; /* Slot A (boot_a / engineering_cdt_a) */
    return EFI_SUCCESS;
}

static QCOM_MEM_CARDINFO_PROTOCOL mMemCardInfo = {
    0x00010000ULL,
    StubGetCardInfo,
    StubGetBootLU
};

#pragma pack(1)
typedef struct {
    VENDOR_DEVICE_PATH       LunVendor;
    EFI_DEVICE_PATH_PROTOCOL End;
} UFS_LUN_DP;
#pragma pack()

static UFS_LUN_DP mUfsLu0Dp = {
    { { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof(VENDOR_DEVICE_PATH), 0 } },
      { 0x860845c1, 0xbe09, 0x4355, { 0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a } } },
    { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

static EFI_STATUS EFIAPI StubLu0Reset(EFI_BLOCK_IO_PROTOCOL *This, BOOLEAN Extended)
{
    (VOID)This;
    (VOID)Extended;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI StubLu0Read(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buf)
{
    (VOID)This;
    (VOID)MediaId;
    (VOID)Lba;
    (VOID)Size;
    (VOID)Buf;
    return EFI_NO_MEDIA;
}

static EFI_STATUS EFIAPI StubLu0Write(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buf)
{
    (VOID)This;
    (VOID)MediaId;
    (VOID)Lba;
    (VOID)Size;
    (VOID)Buf;
    return EFI_WRITE_PROTECTED;
}

static EFI_STATUS EFIAPI StubLu0Flush(EFI_BLOCK_IO_PROTOCOL *This)
{
    (VOID)This;
    return EFI_SUCCESS;
}

static EFI_BLOCK_IO_MEDIA mUfsLu0Media = {
    0U,     /* MediaId */
    FALSE,  /* RemovableMedia */
    TRUE,   /* MediaPresent (GetBlkIOHandles selects handle; reads return EFI_NO_MEDIA) */
    FALSE,  /* LogicalPartition */
    TRUE,   /* ReadOnly */
    FALSE,  /* WriteCaching */
    4096U,  /* BlockSize */
    0U,     /* IoAlign */
    0ULL    /* LastBlock */
};

static EFI_BLOCK_IO_PROTOCOL mUfsLu0BlockIo = {
    EFI_BLOCK_IO_PROTOCOL_REVISION,
    &mUfsLu0Media,
    StubLu0Reset,
    StubLu0Read,
    StubLu0Write,
    StubLu0Flush
};

static EFI_HANDLE mUfsLu0Handle = NULL;

VOID PublishUfsLu0Compat(struct mailbox *Box)
{
    EFI_STATUS st = gBS->InstallMultipleProtocolInterfaces(
        &mUfsLu0Handle,
        &gEfiDevicePathProtocolGuid, &mUfsLu0Dp,
        &gEfiBlockIoProtocolGuid, &mUfsLu0BlockIo,
        &mEfiMemCardInfoProtocolGuid, &mMemCardInfo,
        NULL);
    pad_log_hex(Box, "[PadUfsEsp] UFS_LU0/MemCardInfo stub", st);
}

typedef struct {
    UINT8                 Lun;
    UINT32                BlockBytes;
    BOOLEAN               Valid;
    EFI_HANDLE            Handle;
    EFI_BLOCK_IO_MEDIA    Media;
    EFI_BLOCK_IO_PROTOCOL Block;
    UFS_LUN_DP            Path;
} UFS_RO_LUN;

static UFS_RO_LUN mExtraLuns[6];

static EFI_STATUS EFIAPI RoLunReset(EFI_BLOCK_IO_PROTOCOL *This, BOOLEAN Extended)
{
    (VOID)This;
    (VOID)Extended;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI RoLunRead(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buf)
{
    UFS_RO_LUN *l = NULL;
    UINT64 blocks;
    UINT32 maxChunkBlocks;
    UINT8 *dst;
    UINT64 curLba;

    for (UINT8 lun = 1; lun <= 5; ++lun) {
        if (mExtraLuns[lun].Valid && This == &mExtraLuns[lun].Block) {
            l = &mExtraLuns[lun];
            break;
        }
    }
    if (!l || !Buf) {
        return EFI_INVALID_PARAMETER;
    }
    if (MediaId != l->Media.MediaId) {
        return EFI_MEDIA_CHANGED;
    }
    if (!Size) {
        return EFI_SUCCESS;
    }
    if (Size % l->BlockBytes) {
        return EFI_BAD_BUFFER_SIZE;
    }
    blocks = Size / l->BlockBytes;
    if (Lba > l->Media.LastBlock || blocks > (l->Media.LastBlock - Lba + 1ULL)) {
        return EFI_INVALID_PARAMETER;
    }
    if (Lba + blocks - 1ULL > 0xFFFFFFFFULL) {
        return EFI_UNSUPPORTED;
    }

    maxChunkBlocks = UFS_MAX_TRANSFER_BYTES / l->BlockBytes;
    if (maxChunkBlocks > 0xFFFFU) {
        maxChunkBlocks = 0xFFFFU;
    }
    dst = (UINT8 *)Buf;
    curLba = Lba;
    while (blocks > 0) {
        UINT16 chunk = (UINT16)(blocks > maxChunkBlocks ? maxChunkBlocks : blocks);
        EFI_STATUS st = UfsReadLun(l->Lun, l->BlockBytes, (UINT32)curLba, chunk, dst);
        if (EFI_ERROR(st)) {
            return st;
        }
        dst += (UINTN)chunk * l->BlockBytes;
        curLba += chunk;
        blocks -= chunk;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI RoLunWrite(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Size, VOID *Buf)
{
    (VOID)This;
    (VOID)MediaId;
    (VOID)Lba;
    (VOID)Size;
    (VOID)Buf;
    return EFI_WRITE_PROTECTED;
}

static EFI_STATUS EFIAPI RoLunFlush(EFI_BLOCK_IO_PROTOCOL *This)
{
    (VOID)This;
    return EFI_SUCCESS;
}

static BOOLEAN PartNameEqAscii(CONST CHAR16 *Name, CONST CHAR8 *Wanted)
{
    UINTN i = 0;
    while (Wanted[i] && i < 36 && Name[i] == (CHAR16)Wanted[i]) {
        ++i;
    }
    return !Wanted[i] && (i == 36 || !Name[i]);
}

VOID PublishExtraLunsReadOnly(struct mailbox *Box)
{
    for (UINT8 lun = 1; lun <= 5; ++lun) {
        UINT64 last = 0;
        UINT32 blk = 0;
        EFI_STATUS st = UfsReadCapacityLun(lun, &last, &blk);
        UFS_RO_LUN *l;
        if (EFI_ERROR(st) || (blk != 4096U && blk != 512U) || last < 2ULL) {
            continue;
        }
        l = &mExtraLuns[lun];
        ZeroMem(l, sizeof(*l));
        l->Lun = lun;
        l->BlockBytes = blk;
        l->Media.MediaId = (UINT32)(10U + lun);
        l->Media.RemovableMedia = FALSE;
        l->Media.MediaPresent = TRUE;
        l->Media.LogicalPartition = FALSE;
        l->Media.ReadOnly = TRUE;
        l->Media.WriteCaching = FALSE;
        l->Media.BlockSize = blk;
        l->Media.IoAlign = 0U;
        l->Media.LastBlock = last;
        l->Block = (EFI_BLOCK_IO_PROTOCOL){
            EFI_BLOCK_IO_PROTOCOL_REVISION, &l->Media, RoLunReset, RoLunRead, RoLunWrite, RoLunFlush
        };
        l->Path.LunVendor.Header.Type = HARDWARE_DEVICE_PATH;
        l->Path.LunVendor.Header.SubType = HW_VENDOR_DP;
        l->Path.LunVendor.Header.Length[0] = (UINT8)sizeof(VENDOR_DEVICE_PATH);
        l->Path.LunVendor.Header.Length[1] = 0;
        CopyMem(&l->Path.LunVendor.Guid, &mUfsLunGuids[lun], sizeof(EFI_GUID));
        l->Path.End.Type = END_DEVICE_PATH_TYPE;
        l->Path.End.SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
        l->Path.End.Length[0] = (UINT8)sizeof(EFI_DEVICE_PATH_PROTOCOL);
        l->Path.End.Length[1] = 0;
        st = gBS->InstallMultipleProtocolInterfaces(
            &l->Handle,
            &gEfiBlockIoProtocolGuid, &l->Block,
            &gEfiDevicePathProtocolGuid, &l->Path,
            NULL);
        if (!EFI_ERROR(st)) {
            l->Valid = TRUE;
            (VOID)gBS->ConnectController(l->Handle, NULL, NULL, TRUE);
            pad_log_hex(Box, "[PadUfsEsp] RO LUN connected", lun);
        }
    }
}

VOID ReconnectExtraLunsForFat(VOID)
{
    EFI_HANDLE *piHandles = NULL;
    UINTN piCount = 0;

    for (UINT8 lun = 1; lun <= 5; ++lun) {
        if (mExtraLuns[lun].Valid && mExtraLuns[lun].Handle) {
            (VOID)gBS->ConnectController(mExtraLuns[lun].Handle, NULL, NULL, TRUE);
        }
    }
    if (!EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &piCount, &piHandles))) {
        for (UINTN i = 0; i < piCount; ++i) {
            EFI_PARTITION_INFO_PROTOCOL *pi = NULL;
            if (!EFI_ERROR(gBS->HandleProtocol(piHandles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&pi)) &&
                pi != NULL && pi->Type == PARTITION_TYPE_GPT &&
                (PartNameEqAscii(pi->Info.Gpt.PartitionName, "unixnu-boot") ||
                 PartNameEqAscii(pi->Info.Gpt.PartitionName, "modem_a") ||
                 PartNameEqAscii(pi->Info.Gpt.PartitionName, "modem_b"))) {
                (VOID)gBS->ConnectController(piHandles[i], NULL, NULL, TRUE);
            }
        }
        gBS->FreePool(piHandles);
    }
}
