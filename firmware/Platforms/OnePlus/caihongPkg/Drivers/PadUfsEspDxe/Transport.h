// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Uefi.h>
#include "PadCheckpoint.h"
#include "UfsDmaLayout.h"

const CHAR8 *UfsStage(VOID);
EFI_STATUS UfsStart(struct mailbox *Box, UINT64 *Last, UINT32 *BlockBytes);
EFI_STATUS UfsRead(UINT32 Lba, UINT16 Blocks, VOID *Buffer);
// WRITE(10) with forced unit access; only the macos_nvram window calls it.
EFI_STATUS UfsWrite(UINT32 Lba, UINT16 Blocks, CONST VOID *Buffer);
EFI_STATUS UfsReadCapacityLun(UINT8 Lun, UINT64 *Last, UINT32 *BlockBytes);
EFI_STATUS UfsReadLun(UINT8 Lun, UINT32 BlockBytes, UINT32 Lba, UINT16 Blocks, VOID *Buffer);
EFI_STATUS UfsStop(struct mailbox *Box);
#define UFS_DATA_BYTES UFS_MAX_TRANSFER_BYTES
#define UFS_IOVA_BASE  0x40000000U
