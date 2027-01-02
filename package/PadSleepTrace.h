// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if !defined(KERNEL)
#include <stdio.h>
#endif

namespace pad_sleep_trace {

constexpr char kMagic[8] = {'P', 'A', 'D', 'S', 'L', 'P', 'T', 'R'};
constexpr uint32_t kVersion = 1u;
constexpr uint32_t kNvramSlot = 16u;
constexpr uint32_t kMaxEntries = 160u;

constexpr uint32_t kFlagEnabled = 1u << 0;
constexpr uint32_t kFlagInProgress = 1u << 1;
constexpr uint32_t kFlagFinished = 1u << 2;
constexpr uint32_t kFlagError = 1u << 3;

enum Step : uint16_t {
    kNone = 0,
    kBootArmed = 1,
    kWillSleepEnter = 10,
    kPrepUsbEnter = 11,
    kPrepUsbDone = 110,
    kPrepTorchEnter = 12,
    kPrepTorchDone = 120,
    kPrepCamEnter = 13,
    kCamDrainCheck = 131,
    kCamDrainIfeReset = 132,
    kCamDrainQchan = 133,
    kCamParkLeafGates = 134,
    kCamParkGdsc = 135,
    kCamParkCoreAhbNoc = 136,
    kCamParkSourcesPll = 137,
    kCamReleaseVotes = 138,
    kPrepCamDone = 139,
    kPrepAudioEnter = 14,
    kPrepAudioDone = 140,
    kPrepSensorsEnter = 15,
    kPrepSensorsDone = 150,
    kPrepPencilEnter = 16,
    kPrepPencilDone = 160,
    kPrepGlinkEnter = 17,
    kPrepGlinkDone = 170,
    kPrepWifiEnter = 18,
    kWifiNetSleep = 181,
    kWifiAwdlQuiesce = 182,
    kWifiMsiMask = 183,
    kWifiStop = 184,
    kWifiKick = 185,
    kWifiSuspendPci = 186,
    kWifiSuspendPciDone = 187,
    kWifiAckPosted = 188,
    kWifiResumeEnter = 280,
    kWifiRetrainEnter = 281,
    kWifiTrainGpio = 282,
    kWifiTrainGdsc = 283,
    kWifiTrainClocks = 284,
    kWifiTrainPhy = 285,
    kWifiTrainEnum = 286,
    kWifiRetrainDone = 287,
    kWifiNwStartEnter = 288,
    kWifiResumeDone = 289,
    kPrepWifiDone = 180,
    kPrepIdleEnter = 19,
    kPrepIdleDone = 190,
    kPrepDisplayEnter = 20,
    kPrepDisplayDone = 200,
    kPrepGpuEnter = 21,
    kPrepGpuDone = 210,
    kWillSleepReady = 22,
    kWillNotSleep = 23,
    kWillPowerOn = 24,
    kHasPoweredOnEnter = 25,
    kHasPoweredOnDone = 250,
    kRestoreEnter = 260,
    kRestoreWifi = 261,
    kRestoreGlink = 262,
    kRestoreCam = 263,
    kRestoreUsb = 264,
    kRestoreDone = 269,
    kIoCpuSleepEnter = 30,
    kM1RunEnter = 31,
    kM1OnlineChecked = 32,
    kM1Gathered = 33,
    kM1Frozen = 34,
    kM1Quiesced = 35,
    kM1Held = 36,
    kM1Waited = 37,
    kM1Thawed = 38,
    kM1Activated = 39,
    kM1Released = 40,
    kIoCpuSleepExit = 41,
};

struct Entry {
    uint32_t seq;
    uint32_t uptimeMs;
    uint16_t step;
    uint16_t cpu;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
};
static_assert(sizeof(Entry) == 24, "PadSleepTrace Entry size mismatch");

struct Page {
    char magic[8];
    uint32_t version;
    uint32_t flags;
    uint64_t bootToken;
    uint32_t writeSeq;
    uint32_t totalEvents;
    uint32_t stageCap;
    uint32_t lastStep;
    uint32_t lastArg0;
    uint32_t lastArg1;
    uint32_t lastArg2;
    uint32_t crc32;
    uint32_t reserved[2];
    Entry entries[kMaxEntries];
    uint8_t pad[192];
};
static_assert(sizeof(Page) == 4096, "PadSleepTrace Page must fit one 4K sector");

inline uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8; ++b) {
            const uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return ~crc;
}

inline uint32_t computeCrc(const Page &page) {
    const auto *raw = reinterpret_cast<const uint8_t *>(&page);
    const size_t crcOff = offsetof(Page, crc32);
    uint32_t crc = crc32Update(0u, raw, crcOff);
    const uint32_t zero = 0u;
    crc = crc32Update(crc, reinterpret_cast<const uint8_t *>(&zero), sizeof(zero));
    return crc32Update(crc, raw + crcOff + sizeof(uint32_t), sizeof(Page) - crcOff - sizeof(uint32_t));
}

inline void initPage(Page &page, uint64_t bootToken, uint32_t stageCap) {
    memset(&page, 0, sizeof(page));
    memcpy(page.magic, kMagic, sizeof(kMagic));
    page.version = kVersion;
    page.flags = kFlagEnabled;
    page.bootToken = bootToken;
    page.stageCap = stageCap;
    page.crc32 = computeCrc(page);
}

inline void appendEvent(Page &page, uint32_t uptimeMs, uint16_t step, uint16_t cpu,
                        uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    const uint32_t seq = page.totalEvents + 1u;
    const uint32_t idx = (seq - 1u) % kMaxEntries;
    Entry &e = page.entries[idx];
    e.seq = seq;
    e.uptimeMs = uptimeMs;
    e.step = step;
    e.cpu = cpu;
    e.arg0 = arg0;
    e.arg1 = arg1;
    e.arg2 = arg2;
    page.totalEvents = seq;
    page.lastStep = step;
    page.lastArg0 = arg0;
    page.lastArg1 = arg1;
    page.lastArg2 = arg2;
    if (step == kWillSleepEnter) {
        page.flags = (page.flags | kFlagInProgress) & ~kFlagFinished;
    } else if (step == kHasPoweredOnDone || step == kWillNotSleep) {
        page.flags = (page.flags | kFlagFinished) & ~kFlagInProgress;
    }
    page.crc32 = computeCrc(page);
}

inline void sealForWrite(Page &page) {
    ++page.writeSeq;
    page.crc32 = computeCrc(page);
}

inline bool validPage(const Page &page) {
    if (memcmp(page.magic, kMagic, sizeof(kMagic)) != 0) return false;
    if (page.version != kVersion) return false;
    if (!page.bootToken) return false;
    return computeCrc(page) == page.crc32;
}

inline const char *stepName(uint16_t step) {
    switch (step) {
        case kBootArmed: return "boot_armed";
        case kWillSleepEnter: return "will_sleep_enter";
        case kPrepUsbEnter: return "prep_usb_enter";
        case kPrepUsbDone: return "prep_usb_done";
        case kPrepTorchEnter: return "prep_torch_enter";
        case kPrepTorchDone: return "prep_torch_done";
        case kPrepCamEnter: return "prep_cam_enter";
        case kCamDrainCheck: return "cam_drain_check";
        case kCamDrainIfeReset: return "cam_drain_ife_reset";
        case kCamDrainQchan: return "cam_drain_qchan";
        case kCamParkLeafGates: return "cam_park_leaf_gates";
        case kCamParkGdsc: return "cam_park_gdsc";
        case kCamParkCoreAhbNoc: return "cam_park_core_ahb_noc";
        case kCamParkSourcesPll: return "cam_park_sources_pll";
        case kCamReleaseVotes: return "cam_release_votes";
        case kPrepCamDone: return "prep_cam_done";
        case kPrepAudioEnter: return "prep_audio_enter";
        case kPrepAudioDone: return "prep_audio_done";
        case kPrepSensorsEnter: return "prep_sensors_enter";
        case kPrepSensorsDone: return "prep_sensors_done";
        case kPrepPencilEnter: return "prep_pencil_enter";
        case kPrepPencilDone: return "prep_pencil_done";
        case kPrepGlinkEnter: return "prep_glink_enter";
        case kPrepGlinkDone: return "prep_glink_done";
        case kPrepWifiEnter: return "prep_wifi_enter";
        case kWifiNetSleep: return "wifi_net_sleep";
        case kWifiAwdlQuiesce: return "wifi_awdl_quiesce";
        case kWifiMsiMask: return "wifi_msi_mask";
        case kWifiStop: return "wifi_stop";
        case kWifiKick: return "wifi_kick";
        case kWifiSuspendPci: return "wifi_suspend_pci";
        case kWifiSuspendPciDone: return "wifi_suspend_pci_done";
        case kWifiAckPosted: return "wifi_ack_posted";
        case kWifiResumeEnter: return "wifi_resume_enter";
        case kWifiRetrainEnter: return "wifi_retrain_enter";
        case kWifiTrainGpio: return "wifi_train_gpio";
        case kWifiTrainGdsc: return "wifi_train_gdsc";
        case kWifiTrainClocks: return "wifi_train_clocks";
        case kWifiTrainPhy: return "wifi_train_phy";
        case kWifiTrainEnum: return "wifi_train_enum";
        case kWifiRetrainDone: return "wifi_retrain_done";
        case kWifiNwStartEnter: return "wifi_nw_start_enter";
        case kWifiResumeDone: return "wifi_resume_done";
        case kPrepWifiDone: return "prep_wifi_done";
        case kPrepIdleEnter: return "prep_idle_enter";
        case kPrepIdleDone: return "prep_idle_done";
        case kPrepDisplayEnter: return "prep_display_enter";
        case kPrepDisplayDone: return "prep_display_done";
        case kPrepGpuEnter: return "prep_gpu_enter";
        case kPrepGpuDone: return "prep_gpu_done";
        case kWillSleepReady: return "will_sleep_ready";
        case kWillNotSleep: return "will_not_sleep";
        case kWillPowerOn: return "will_power_on";
        case kHasPoweredOnEnter: return "has_powered_on_enter";
        case kHasPoweredOnDone: return "has_powered_on_done";
        case kRestoreEnter: return "restore_enter";
        case kRestoreWifi: return "restore_wifi";
        case kRestoreGlink: return "restore_glink";
        case kRestoreCam: return "restore_cam";
        case kRestoreUsb: return "restore_usb";
        case kRestoreDone: return "restore_done";
        case kIoCpuSleepEnter: return "iocpu_sleep_enter";
        case kM1RunEnter: return "m1_run_enter";
        case kM1OnlineChecked: return "m1_online_checked";
        case kM1Gathered: return "m1_gathered";
        case kM1Frozen: return "m1_frozen";
        case kM1Quiesced: return "m1_quiesced";
        case kM1Held: return "m1_held";
        case kM1Waited: return "m1_waited";
        case kM1Thawed: return "m1_thawed";
        case kM1Activated: return "m1_activated";
        case kM1Released: return "m1_released";
        case kIoCpuSleepExit: return "iocpu_sleep_exit";
        default: return "unknown";
    }
}

template <class AppendFn>
inline void formatPage(const Page &page, uint64_t currentBootToken, unsigned maxTail, AppendFn append) {
    if (!validPage(page)) {
        append("sleep_trace: none\n");
        return;
    }
    const bool sameBoot = (currentBootToken != 0 && page.bootToken == currentBootToken);
    char line[256];
    snprintf(line, sizeof(line),
             "sleep_trace: valid=1 same_boot=%u token=0x%016llx flags=0x%x cap=%u writes=%u events=%u "
             "last=%u(%s) args=0x%x/0x%x/0x%x\n",
             sameBoot ? 1u : 0u,
             static_cast<unsigned long long>(page.bootToken),
             page.flags,
             page.stageCap,
             page.writeSeq,
             page.totalEvents,
             page.lastStep,
             stepName(static_cast<uint16_t>(page.lastStep)),
             page.lastArg0,
             page.lastArg1,
             page.lastArg2);
    append(line);
    const uint32_t stored = page.totalEvents < kMaxEntries ? page.totalEvents : kMaxEntries;
    const uint32_t show = (maxTail && maxTail < stored) ? maxTail : stored;
    const uint32_t firstSeq = page.totalEvents - show + 1u;
    for (uint32_t s = firstSeq; s <= page.totalEvents; ++s) {
        const Entry &e = page.entries[(s - 1u) % kMaxEntries];
        if (e.seq != s) continue;
        snprintf(line, sizeof(line),
                 "  #%u t=%ums cpu=%u step=%u(%s) a=0x%x,0x%x,0x%x\n",
                 e.seq, e.uptimeMs, e.cpu, e.step, stepName(e.step), e.arg0, e.arg1, e.arg2);
        append(line);
    }
}

} // namespace pad_sleep_trace
