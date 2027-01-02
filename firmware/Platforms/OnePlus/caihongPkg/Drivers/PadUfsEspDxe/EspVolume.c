// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exposes OPD2404 unixnu-boot (FAT32, read-only) and macos_nvram (writable).
#include "EspVolume.h"
#include "PadBoardRegisters.h"
#include "UfsGpt.h"
#include <Guid/Gpt.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/SimpleFileSystem.h>

#pragma pack(1)
typedef struct {
    VENDOR_DEVICE_PATH       Vendor;
    EFI_DEVICE_PATH_PROTOCOL End;
} UFS_WINDOW_PATH;
#pragma pack()

typedef struct {
    EFI_LBA                     First;
    EFI_LBA                     Last;
    BOOLEAN                     Found;
    BOOLEAN                     Invalid;
    EFI_HANDLE                  Handle;
    EFI_BLOCK_IO_MEDIA          Media;
    EFI_BLOCK_IO_PROTOCOL       Block;
    EFI_PARTITION_INFO_PROTOCOL Partition;
    UFS_WINDOW_PATH             Path;
} UFS_WINDOW;

#define NVRAM_WINDOW (&mWindows[1])
static UFS_WINDOW mWindows[2] = {
    {
        .Path = {
            { { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof(VENDOR_DEVICE_PATH), 0 } },
              { 0x2cd99ec4, 0xdaa0, 0x4467, { 0xa6, 0x87, 0xb0, 0x05, 0xf4, 0xe4, 0xa3, 0x31 } } },
            { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
        }
    },
    {
        .Path = {
            { { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof(VENDOR_DEVICE_PATH), 0 } },
              { 0x2cd99ec6, 0xdaa0, 0x4467, { 0xa6, 0x87, 0xb0, 0x05, 0xf4, 0xe4, 0xa3, 0x31 } } },
            { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
        }
    }
};

static EFI_STATUS Transfer(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Bytes, VOID *Buffer, BOOLEAN Write)
{
    UFS_WINDOW *win = NULL;
    for (UINTN i = 0; i < ARRAY_SIZE(mWindows); ++i) {
        if (This == &mWindows[i].Block) {
            win = &mWindows[i];
        }
    }
    if (!win || !Buffer) return EFI_INVALID_PARAMETER;
    if (Write && win != NVRAM_WINDOW) return EFI_WRITE_PROTECTED;
    if (!win->Media.MediaPresent) return EFI_NO_MEDIA;
    if (MediaId != win->Media.MediaId) return EFI_MEDIA_CHANGED;
    if (Bytes % win->Media.BlockSize) return EFI_BAD_BUFFER_SIZE;
    if (!Bytes) return EFI_SUCCESS;
    UINT64 blocks = Bytes / win->Media.BlockSize;
    if (Lba > win->Media.LastBlock || blocks - 1 > win->Media.LastBlock - Lba) {
        return EFI_INVALID_PARAMETER;
    }
    UINT8 *next = Buffer;
    while (blocks) {
        UINT16 count = (UINT16)MIN(blocks, UFS_DATA_BYTES / win->Media.BlockSize);
        EFI_STATUS status = Write ? UfsWrite((UINT32)(win->First + Lba), count, next) :
                                    UfsRead((UINT32)(win->First + Lba), count, next);
        if (EFI_ERROR(status)) return status;
        blocks -= count;
        Lba += count;
        next += count * win->Media.BlockSize;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI ReadBlocks(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Bytes, VOID *Buffer)
{
    return Transfer(This, MediaId, Lba, Bytes, Buffer, FALSE);
}

static EFI_STATUS EFIAPI WriteBlocks(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN Bytes, VOID *Buffer)
{
    return Transfer(This, MediaId, Lba, Bytes, Buffer, TRUE);
}

static EFI_STATUS EFIAPI Flush(EFI_BLOCK_IO_PROTOCOL *This) { (VOID)This; return EFI_SUCCESS; }
static EFI_STATUS EFIAPI Reset(EFI_BLOCK_IO_PROTOCOL *This, BOOLEAN Extended) { (VOID)This; (VOID)Extended; return EFI_SUCCESS; }

static VOID RecordMatch(UFS_WINDOW *Win, CONST EFI_PARTITION_ENTRY *Part)
{
    if (Win->Found || Part->EndingLBA < Part->StartingLBA || Part->EndingLBA > MAX_UINT32) {
        Win->Invalid = TRUE;
        return;
    }
    Win->First = Part->StartingLBA;
    Win->Last  = Part->EndingLBA;
    Win->Found = TRUE;
    CopyMem(&Win->Partition.Info.Gpt, Part, sizeof(Win->Partition.Info.Gpt));
}

static BOOLEAN NameIs(CONST CHAR16 *Name, CONST CHAR8 *Wanted)
{
    UINTN i = 0;
    while (Wanted[i] && i < 36 && Name[i] == (CHAR16)Wanted[i]) ++i;
    return !Wanted[i] && (i == 36 || !Name[i]);
}

static EFI_STATUS FindPartitions(UINT64 Last, UINT32 BlockBytes)
{
    for (UINTN i = 0; i < ARRAY_SIZE(mWindows); ++i) {
        mWindows[i].Found = mWindows[i].Invalid = FALSE;
    }
    UINT8 *sector = AllocatePool(BlockBytes);
    if (!sector) return EFI_OUT_OF_RESOURCES;
    UFS_GPT_HEADER header;
    EFI_STATUS status = UfsRead(1, 1, sector);
    if (!EFI_ERROR(status)) {
        status = UfsGptParseHeader(sector, BlockBytes, Last, BlockBytes, &header);
    }
    FreePool(sector);
    if (EFI_ERROR(status)) return status;

    UINTN blocks = (header.ArrayBytes + BlockBytes - 1) / BlockBytes;
    UINT8 *entries = AllocatePool(blocks * BlockBytes);
    if (!entries) return EFI_OUT_OF_RESOURCES;
    status = UfsRead((UINT32)header.EntryLba, (UINT16)blocks, entries);
    UINTN active;
    if (!EFI_ERROR(status)) {
        status = UfsGptCheckEntries(entries, header.ArrayBytes, &header, &active);
    }
    if (!EFI_ERROR(status)) {
        STATIC CONST UINT8 NvramType[16] = UFS_NVRAM_TYPE_GUID;
        STATIC CONST CHAR16 wantedEsp[] = UFS_ESP_NAME;
        for (UINTN i = 0; i < header.Entries; ++i) {
            EFI_PARTITION_ENTRY *part = (VOID *)(entries + i * header.EntryBytes);
            if (sizeof(wantedEsp) <= sizeof(part->PartitionName) &&
                !CompareMem(part->PartitionName, wantedEsp, sizeof(wantedEsp))) {
                RecordMatch(&mWindows[0], part);
            } else if (!CompareMem(&part->PartitionTypeGUID, NvramType, sizeof(NvramType)) &&
                       NameIs(part->PartitionName, UFS_NVRAM_NAME)) {
                RecordMatch(NVRAM_WINDOW, part);
            }
        }
        if (mWindows[0].Invalid) {
            status = EFI_COMPROMISED_DATA;
        } else if (!mWindows[0].Found) {
            status = EFI_NOT_FOUND;
        }
    }
    FreePool(entries);
    return status;
}

static EFI_STATUS PublishWindow(UFS_WINDOW *Win, UINT32 MediaId, UINT8 IsSystem, UINT32 BlockBytes, EFI_HANDLE *Handle)
{
    Win->Media.MediaId = MediaId;
    Win->Media.MediaPresent = TRUE;
    Win->Media.LogicalPartition = TRUE;
    Win->Media.ReadOnly = (Win != NVRAM_WINDOW);
    Win->Media.BlockSize = BlockBytes;
    Win->Media.LastBlock = Win->Last - Win->First;
    Win->Block = (EFI_BLOCK_IO_PROTOCOL){
        EFI_BLOCK_IO_PROTOCOL_REVISION, &Win->Media, Reset, ReadBlocks, WriteBlocks, Flush
    };
    Win->Partition.Revision = EFI_PARTITION_INFO_PROTOCOL_REVISION;
    Win->Partition.Type = PARTITION_TYPE_GPT;
    Win->Partition.System = IsSystem;
    return gBS->InstallMultipleProtocolInterfaces(
        Handle,
        &gEfiBlockIoProtocolGuid, &Win->Block,
        &gEfiDevicePathProtocolGuid, &Win->Path,
        &gEfiPartitionInfoProtocolGuid, &Win->Partition,
        NULL
    );
}

VOID UfsRecord(struct mailbox *Box, CONST CHAR8 *Text)
{
    checkpoint(Box, Text);
}

EFI_STATUS UfsOpenEsp(struct mailbox *Box, ESP_VOLUME *Volume)
{
    UINT64 last = 0;
    SetMem(Volume, sizeof(*Volume), 0);
    Volume->FsStatus = EFI_NOT_STARTED;

    EFI_STATUS status = UfsStart(Box, &last, &Volume->BlockBytes);
    Volume->Stage = UfsStage();
    if (EFI_ERROR(status)) {
        return status;
    }

    Volume->Stage = "GPT";
    checkpoint(Box, "UFS GPT\n");
    status = FindPartitions(last, Volume->BlockBytes);
    if (EFI_ERROR(status)) {
        pad_log_hex(Box, "UFS GPT err", status);
        return status;
    }

    Volume->First = mWindows[0].First;
    Volume->Last  = mWindows[0].Last;
    Volume->Stage = "publish unixnu-boot";
    status = PublishWindow(&mWindows[0], 1, 1, Volume->BlockBytes, &mWindows[0].Handle);
    if (EFI_ERROR(status)) {
        return status;
    }
    Volume->Handle = mWindows[0].Handle;

    if (NVRAM_WINDOW->Found && !NVRAM_WINDOW->Invalid) {
        (VOID)PublishWindow(NVRAM_WINDOW, 2, 0, Volume->BlockBytes, &NVRAM_WINDOW->Handle);
        checkpoint(Box, "macos_nvram published (RW)\n");
    }

    Volume->Stage = "connect FAT";
    (VOID)gBS->ConnectController(Volume->Handle, NULL, NULL, TRUE);
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs = NULL;
    Volume->FsStatus = gBS->HandleProtocol(Volume->Handle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (!EFI_ERROR(Volume->FsStatus) && Fs != NULL) {
        Volume->FsStatus = Fs->OpenVolume(Fs, &Volume->Root);
    }
    return EFI_SUCCESS;
}

EFI_STATUS UfsCloseEsp(struct mailbox *Box, ESP_VOLUME *Volume)
{
    (VOID)Volume;
    return UfsStop(Box);
}
