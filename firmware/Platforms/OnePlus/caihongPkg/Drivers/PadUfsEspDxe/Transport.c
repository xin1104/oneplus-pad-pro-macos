// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ported from yzddmr6/onepluspad-2pro-macos firmware/ufs-loader/Transport.c
// Adapted for OnePlus Pad Pro (OPD2404 / caihong / SM8650).
#include "Transport.h"
#include "PadBoardRegisters.h"
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>

extern CONST CHAR8 *UfsAttachStream(UINT64 *Tables, UINT64 Dma, UINT32 Pages);
extern CONST CHAR8 *UfsReleaseContext(VOID);

static UINT8  *mTrl, *mCommand, *mData;
static UINT32  mBlockBytes;
static BOOLEAN mClaimed;
static const CHAR8 *mStage = "start";

const CHAR8 *UfsStage(VOID) { return mStage; }

static VOID Stage(struct mailbox *Box, const CHAR8 *Name)
{
    mStage = Name;
    checkpoint(Box, Name);
    checkpoint(Box, "\n");
}

#define COMMAND_IOVA (UFS_IOVA_BASE + EFI_PAGE_SIZE)
#define DATA_IOVA    (COMMAND_IOVA + EFI_PAGE_SIZE)
#define FATAL_STATUS (BIT7 | BIT11 | BIT12 | BIT16 | BIT17 | BIT18)
#define UIC_ERROR_BIT BIT10

static UINT32 ReadReg(UINTN Reg) { return MmioRead32(UFS_HC_BASE + Reg); }
static VOID   WriteReg(UINTN Reg, UINT32 Value) { MmioWrite32(UFS_HC_BASE + Reg, Value); }

static BOOLEAN WaitReg(UINTN Reg, UINT32 Mask, UINT32 Expected, UINTN Ms)
{
    UINT64 start = pad_counter();
    UINT64 limit = (pad_frequency() / 1000ULL) * Ms;
    do {
        if ((ReadReg(Reg) & Mask) == Expected) {
            return TRUE;
        }
    } while (pad_counter() - start < limit);
    return FALSE;
}

static EFI_STATUS LinkCommand(UINT32 Op, UINT32 Argument, UINT32 *Result)
{
    UINT32 transition = (Op == 0x18) ? BIT5 : 0;
    if (!WaitReg(0x30, BIT3, BIT3, 100)) {
        return EFI_TIMEOUT;
    }
    WriteReg(0x20, BIT10 | transition);
    WriteReg(0x94, Argument);
    WriteReg(0x98, 0);
    WriteReg(0x9c, 0);
    WriteReg(0x90, Op);
    if (!WaitReg(0x20, BIT10, BIT10, 100)) {
        return EFI_TIMEOUT;
    }
    *Result = ReadReg(0x98) & 0xff;
    if (transition && (*Result || !WaitReg(0x20, transition, transition, 500))) {
        return EFI_DEVICE_ERROR;
    }
    if (ReadReg(0x20) & FATAL_STATUS) {
        return EFI_DEVICE_ERROR;
    }
    WriteReg(0x20, BIT10 | transition);
    return EFI_SUCCESS;
}

static EFI_STATUS StartLink(struct mailbox *Box)
{
    UINT32 result = 0;
    EFI_STATUS status;

    // Disable interrupt aggregation & clear stale UIC/error bits left by ABL.
    WriteReg(0x18, 0);
    WriteReg(0x20, ReadReg(0x20));

    // Probe DME_GET(PA_MaxRxHSGear = 0x15710000).
    status = LinkCommand(0x03, 0x15710000, &result);
    if (!EFI_ERROR(status) && result == 0) {
        return EFI_SUCCESS;
    }

    // If link is in Hibern8, issue DME_HIBERNATE_EXIT (0x18).
    checkpoint(Box, "UFS: DME_GET failed, trying Hibern8 exit\n");
    status = LinkCommand(0x18, 0, &result);
    if (EFI_ERROR(status)) {
        // Post-ABL quirk: controller may already be awake, leaving IS.UE/UECDME set.
        // Clear pending interrupt & error status and retry DME_GET once.
        pad_log_hex(Box, "UFS: H8 exit IS", ReadReg(0x20));
        WriteReg(0x20, ReadReg(0x20));
        (VOID)ReadReg(0x38);
        (VOID)ReadReg(0x3c);
        (VOID)ReadReg(0x40);
        (VOID)ReadReg(0x44);
        (VOID)ReadReg(0x48);
    }

    status = LinkCommand(0x03, 0x15710000, &result);
    pad_log_hex(Box, "UFS: DME_GET retry res", result);
    return EFI_ERROR(status) ? status : (result ? EFI_DEVICE_ERROR : EFI_SUCCESS);
}

static EFI_STATUS Submit(UINTN Bytes)
{
    if (ReadReg(0x58) || ReadReg(0x78)) {
        return EFI_NOT_READY;
    }
    if (Bytes) {
        WriteBackInvalidateDataCacheRange(mData, Bytes);
    }
    WriteBackInvalidateDataCacheRange(mCommand, UFS_UCD_BYTES);
    WriteBackInvalidateDataCacheRange(mTrl, 32);
    WriteReg(0x58, 1);
    if (!WaitReg(0x58, 1, 0, 1000)) {
        return EFI_TIMEOUT;
    }
    InvalidateDataCacheRange(mTrl, 32);
    InvalidateDataCacheRange(mCommand, UFS_UCD_BYTES);
    if (Bytes) {
        InvalidateDataCacheRange(mData, Bytes);
    }
    if ((ReadReg(0x20) & FATAL_STATUS) || mTrl[8]) {
        return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS Scsi(UFS_READ_COMMAND Command, BOOLEAN Write, UINT32 Lba, UINT16 Blocks, UINT32 Bytes)
{
    UINT32 transferred;
    EFI_STATUS status = EFI_DEVICE_ERROR;
    for (UINTN attempt = 0; attempt < 5; ++attempt) {
        status = Write ?
            UfsBuildWrite10(mTrl, 32, mCommand, UFS_UCD_BYTES, COMMAND_IOVA, DATA_IOVA, Bytes, 0, 0, Lba, Blocks) :
            UfsBuildReadCommand(mTrl, 32, mCommand, UFS_UCD_BYTES,
                COMMAND_IOVA, DATA_IOVA, Bytes, 0, 0, Command, Lba, Blocks);
        if (EFI_ERROR(status)) {
            return status;
        }
        status = Submit(Bytes);
        if (EFI_ERROR(status)) {
            return status;
        }
        status = UfsCheckReadResponse(mTrl, mCommand, 0, Bytes, &transferred);
        if (!EFI_ERROR(status)) {
            return (transferred == Bytes) ? EFI_SUCCESS : EFI_BAD_BUFFER_SIZE;
        }
        if (!UfsReadRetryable(mTrl, mCommand, 0, 0, Bytes)) {
            break;
        }
        gBS->Stall(20000);
    }
    return status;
}

static EFI_STATUS WakeDevice(struct mailbox *Box)
{
    EFI_STATUS status = UfsBuildNop(mTrl, 32, mCommand, UFS_UCD_BYTES, COMMAND_IOVA, 0);
    if (!EFI_ERROR(status)) status = Submit(0);
    if (!EFI_ERROR(status)) status = UfsCheckNop(mTrl, mCommand, 0);
    if (EFI_ERROR(status)) {
        pad_log_hex(Box, "UFS: NOP failed", status);
        return status;
    }

    status = UfsBuildReadPowerMode(mTrl, 32, mCommand, UFS_UCD_BYTES, COMMAND_IOVA, 0);
    if (!EFI_ERROR(status)) status = Submit(0);
    if (EFI_ERROR(status)) {
        pad_log_hex(Box, "UFS: ReadPowerMode failed", status);
        return status;
    }

    UINT8 *reply = mCommand + UFS_RESPONSE_OFFSET;
    pad_log_hex(Box, "UFS: bCurrentPowerMode", reply[23]);
    if ((reply[0] & 0x3f) != 0x36 || reply[3] || reply[6] || reply[12] != 3 || reply[13] != 2) {
        return EFI_DEVICE_ERROR;
    }
    if (reply[23] == 0x11 || reply[23] == 0) {
        return EFI_SUCCESS;
    }
    if (reply[23] != 0x22 && reply[23] != 0x33) {
        return EFI_NOT_READY;
    }
    for (UINTN attempt = 0; attempt < 20; ++attempt) {
        UINT32 transferred;
        status = UfsBuildResumeActive(mTrl, 32, mCommand, UFS_UCD_BYTES, COMMAND_IOVA, 0);
        if (!EFI_ERROR(status)) status = Submit(0);
        if (EFI_ERROR(status)) return status;
        status = UfsCheckReadResponse(mTrl, mCommand, 0, 0, &transferred);
        if (!EFI_ERROR(status)) {
            gBS->Stall(50000);
            return EFI_SUCCESS;
        }
        if (!UfsReadRetryable(mTrl, mCommand, 0, 0xd0, 0)) {
            break;
        }
        gBS->Stall(10000);
    }
    return status;
}

EFI_STATUS UfsStart(struct mailbox *Box, UINT64 *Last, UINT32 *BlockBytes)
{
    UINTN pages = 2 + EFI_SIZE_TO_PAGES(UFS_DATA_BYTES);

    Stage(Box, "UFS HCI");
    pad_log_hex(Box, "  HCE", ReadReg(0x34));
    pad_log_hex(Box, "  HCS", ReadReg(0x30));
    pad_log_hex(Box, "  IS ", ReadReg(0x20));

    if (!(ReadReg(0x34) & 1) || (ReadReg(0x30) & 15) != 15 ||
        ReadReg(0x58) || ReadReg(0x78) ||
        ((ReadReg(0) & BIT30) && (ReadReg(0x300) & 1))) {
        return EFI_NOT_READY;
    }
    if (ReadReg(0x20) & FATAL_STATUS) {
        checkpoint(Box, "UFS: clearing stale fatal IS\n");
        WriteReg(0x20, ReadReg(0x20));
        if (ReadReg(0x20) & FATAL_STATUS) {
            return EFI_NOT_READY;
        }
    }

    mClaimed = TRUE;
    WriteReg(0x24, 0);
    WriteReg(0x60, 0);
    if (!WaitReg(0x60, 1, 0, 100)) {
        return EFI_TIMEOUT;
    }

    UINT64 *tables = AllocateReservedPages(4);
    mTrl = AllocateReservedPages(pages);
    if (!tables || !mTrl) {
        return EFI_OUT_OF_RESOURCES;
    }
    ZeroMem(tables, 4 * EFI_PAGE_SIZE);
    ZeroMem(mTrl, pages * EFI_PAGE_SIZE);
    mCommand = mTrl + EFI_PAGE_SIZE;
    mData = mCommand + EFI_PAGE_SIZE;

    Stage(Box, "UFS SMMU");
    const CHAR8 *error = UfsAttachStream(tables, (UINTN)mTrl, (UINT32)pages);
    if (error) {
        Stage(Box, error);
        return EFI_DEVICE_ERROR;
    }

    Stage(Box, "UFS link");
    EFI_STATUS status = StartLink(Box);
    if (EFI_ERROR(status)) {
        pad_log_hex(Box, "UFS: StartLink err", status);
        return status;
    }

    WriteReg(0x4c, 0);
    WriteReg(0x50, UFS_IOVA_BASE);
    WriteReg(0x54, 0);
    WriteReg(0x20, ReadReg(0x20));
    WriteReg(0x60, 1);
    if (!WaitReg(0x60, 1, 1, 100) || !WaitReg(0x30, 3, 3, 100)) {
        return EFI_NOT_READY;
    }

    Stage(Box, "UFS power");
    status = WakeDevice(Box);
    if (EFI_ERROR(status)) {
        return status;
    }

    Stage(Box, "UFS LUN0 capacity");
    status = Scsi(UfsReadCapacity16, FALSE, 0, 0, 32);
    if (!EFI_ERROR(status)) {
        status = UfsParseCapacity(mData, 32, Last, BlockBytes);
    }
    if (!EFI_ERROR(status)) {
        mBlockBytes = *BlockBytes;
        pad_log_hex(Box, "  BlockBytes", mBlockBytes);
        pad_log_hex(Box, "  LastLBA", *Last);
    }
    return status;
}

EFI_STATUS UfsRead(UINT32 Lba, UINT16 Blocks, VOID *Buffer)
{
    UINT32 bytes = Blocks * mBlockBytes;
    if (!Blocks || !Buffer || !mBlockBytes || bytes > UFS_DATA_BYTES) {
        return EFI_BAD_BUFFER_SIZE;
    }
    EFI_STATUS status = Scsi(UfsReadLba10, FALSE, Lba, Blocks, bytes);
    if (!EFI_ERROR(status)) {
        CopyMem(Buffer, mData, bytes);
    }
    return status;
}

EFI_STATUS UfsWrite(UINT32 Lba, UINT16 Blocks, CONST VOID *Buffer)
{
    UINT32 bytes = Blocks * mBlockBytes;
    if (!Blocks || !Buffer || !mBlockBytes || bytes > UFS_DATA_BYTES) {
        return EFI_BAD_BUFFER_SIZE;
    }
    CopyMem(mData, Buffer, bytes);
    return Scsi(UfsReadLba10, TRUE, Lba, Blocks, bytes);
}

EFI_STATUS UfsStop(struct mailbox *Box)
{
    if (!mClaimed) {
        return EFI_SUCCESS;
    }
    if (ReadReg(0x58) || ReadReg(0x78)) {
        return EFI_NOT_READY;
    }
    checkpoint(Box, "UFS queue stopping\n");
    WriteReg(0x60, 0);
    if (!WaitReg(0x60, 1, 0, 100)) {
        return EFI_TIMEOUT;
    }
    if (ReadReg(0x58) || ReadReg(0x78)) {
        return EFI_NOT_READY;
    }
    checkpoint(Box, "UFS SMMU context disabling\n");
    if (UfsReleaseContext()) {
        return EFI_DEVICE_ERROR;
    }
    mClaimed = FALSE;
    return EFI_SUCCESS;
}

static EFI_STATUS ScsiReadLun(UINT8 Lun, UFS_READ_COMMAND Command, UINT32 Lba, UINT16 Blocks, UINT32 Bytes)
{
    UINT32 transferred;
    EFI_STATUS status = EFI_DEVICE_ERROR;
    if (!mClaimed || Lun > 7) {
        return EFI_NOT_READY;
    }
    for (UINTN attempt = 0; attempt < 5; ++attempt) {
        status = UfsBuildReadCommand(mTrl, 32, mCommand, UFS_UCD_BYTES,
            COMMAND_IOVA, DATA_IOVA, Bytes, 0, Lun, Command, Lba, Blocks);
        if (EFI_ERROR(status)) {
            return status;
        }
        status = Submit(Bytes);
        if (EFI_ERROR(status)) {
            return status;
        }
        status = UfsCheckReadResponse(mTrl, mCommand, 0, Bytes, &transferred);
        if (!EFI_ERROR(status)) {
            return (transferred == Bytes) ? EFI_SUCCESS : EFI_BAD_BUFFER_SIZE;
        }
        if (!UfsReadRetryable(mTrl, mCommand, 0, Lun, Bytes)) {
            break;
        }
        gBS->Stall(20000);
    }
    return status;
}

EFI_STATUS UfsReadCapacityLun(UINT8 Lun, UINT64 *Last, UINT32 *BlockBytes)
{
    EFI_STATUS status;
    if (!Last || !BlockBytes || !mClaimed) {
        return EFI_NOT_READY;
    }
    status = ScsiReadLun(Lun, UfsReadCapacity16, 0, 0, 32);
    if (!EFI_ERROR(status)) {
        status = UfsParseCapacity(mData, 32, Last, BlockBytes);
    }
    return status;
}

EFI_STATUS UfsReadLun(UINT8 Lun, UINT32 BlockBytes, UINT32 Lba, UINT16 Blocks, VOID *Buffer)
{
    UINT32 bytes = Blocks * BlockBytes;
    EFI_STATUS status;
    if (!mClaimed || !Blocks || !Buffer || !BlockBytes || bytes > UFS_DATA_BYTES) {
        return EFI_BAD_BUFFER_SIZE;
    }
    status = ScsiReadLun(Lun, UfsReadLba10, Lba, Blocks, bytes);
    if (!EFI_ERROR(status)) {
        CopyMem(Buffer, mData, bytes);
    }
    return status;
}
