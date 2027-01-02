// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad Pro (OPD2404 / caihong / SM8650) UFS & SMMU constants.
#pragma once

#define GCC_BASE        0x00100000ULL
#define UFS_HC_BASE     0x01D84000ULL
#define UFS_HC_SIZE     0x00003000ULL
#define UFS_SMMU_BASE   0x15000000ULL
#define UFS_SMMU_SIZE   0x00200000ULL

// Verified on OPD2404 in UniXNU-caihong/package/PadUfsSmmu.h
#define PAD_UFS_STREAM_ID 0x60U
#ifdef __cplusplus
static constexpr unsigned kUfsStream = PAD_UFS_STREAM_ID;
#endif

// GPT partition names & types matching xin1104/oneplus-pad-pro-macos
#define UFS_ESP_NAME          L"unixnu-boot"
#define UFS_NVRAM_NAME        "macos_nvram"
#define UFS_NVRAM_TYPE_GUID   { 0xa9, 0x56, 0x00, 0x7e, 0xbc, 0xc6, 0x77, 0x4a, \
                                0xbd, 0xba, 0xd5, 0x53, 0x5f, 0x1c, 0x82, 0x7b }

// Skip hard abort on SM8750-specific GCC clock offsets; instead verify UFS HCI
// live readiness directly via IS/HCS/CAP registers handed off by stock ABL.
#ifndef PAD_UFS_SKIP_GCC_GATE_CHECK
#define PAD_UFS_SKIP_GCC_GATE_CHECK 1
#endif
