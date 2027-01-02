// SPDX-License-Identifier: BSD-2-Clause-Patent
// Open-source UFSHCI + SMMUv2 UEFI block driver for OnePlus Pad Pro (OPD2404).
// Replaces proprietary Binaries/caihong/QcomPkg/Drivers/UFSDxe/UFSDxe.inf.
#include "CompatLuns.h"
#include "EspVolume.h"
#include <Guid/EventGroup.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>

static ESP_VOLUME     mVolume;
static struct mailbox mBox;
static EFI_EVENT      mExitBootServices;
static EFI_EVENT      mReadyToBoot;

static VOID Record(EFI_STATUS Status, const CHAR8 *Stage)
{
    CHAR8 result[160];
    AsciiSPrint(result, sizeof(result),
        "PadUfsEsp status=0x%Lx first=%Lu last=%Lu block=%u fs=0x%Lx stage=%a\n",
        (UINT64)Status, mVolume.First, mVolume.Last,
        mVolume.BlockBytes, (UINT64)mVolume.FsStatus, Stage);
    UfsRecord(&mBox, result);
}

static VOID EFIAPI StopUfs(EFI_EVENT Event, VOID *Context)
{
    EFI_STATUS status;
    (VOID)Event;
    (VOID)Context;
    status = UfsCloseEsp(&mBox, &mVolume);
    Record(status, EFI_ERROR(status) ? "UFS handoff" : "UFS stopped");
}

static VOID EFIAPI OnReadyToBootConnect(EFI_EVENT Event, VOID *Context)
{
    (VOID)Event;
    (VOID)Context;
    ReconnectExtraLunsForFat();
}

EFI_STATUS EFIAPI PadUfsEspEntry(EFI_HANDLE Image, EFI_SYSTEM_TABLE *System)
{
    EFI_STATUS   status;
    const CHAR8 *stage;
    (VOID)Image;
    (VOID)System;

    checkpoint(&mBox, "PadUfsEspDxe (SM8650 open-source UFS) starting...\n");
    status = UfsOpenEsp(&mBox, &mVolume);
    stage  = mVolume.Stage;
    if (mVolume.Root != NULL) {
        mVolume.Root->Close(mVolume.Root);
        mVolume.Root = NULL;
    }
    PublishUfsLu0Compat(&mBox);
    if (EFI_ERROR(status)) {
        (VOID)UfsCloseEsp(&mBox, &mVolume);
        Record(status, stage);
        return EFI_SUCCESS;
    }

    PublishExtraLunsReadOnly(&mBox);
    (VOID)gBS->CreateEventEx(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnReadyToBootConnect, NULL,
                             &gEfiEventReadyToBootGuid, &mReadyToBoot);

    // BlockIO handles are published; always register ExitBootServices cleanup
    // even if DiskIoDxe/Fat.inf has not bound yet (Fat connects at ReadyToBoot).
    status = gBS->CreateEvent(EVT_SIGNAL_EXIT_BOOT_SERVICES, TPL_NOTIFY,
                              StopUfs, NULL, &mExitBootServices);
    if (EFI_ERROR(status)) {
        Record(status, "ExitBootServices event");
    } else if (EFI_ERROR(mVolume.FsStatus)) {
        Record(EFI_SUCCESS, "BlockIO published (waiting for FAT)");
    } else {
        checkpoint(&mBox, "PadUfsEspDxe: unixnu-boot mounted!\n");
    }
    return EFI_SUCCESS;
}
