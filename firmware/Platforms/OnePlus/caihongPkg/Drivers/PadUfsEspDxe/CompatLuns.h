// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Uefi.h>
#include "PadCheckpoint.h"

VOID PublishUfsLu0Compat(struct mailbox *Box);
VOID PublishExtraLunsReadOnly(struct mailbox *Box);
VOID ReconnectExtraLunsForFat(VOID);
