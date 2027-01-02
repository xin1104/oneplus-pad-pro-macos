# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2404 Apple80211, AWDL wire, IOUC and kernel build contracts."""

import ast
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from tests.test_wave1_kernel_guards import _verify_unified_diff_hunks

ROOT = Path(__file__).resolve().parents[1]
CXX = shutil.which("g++") or shutil.which("clang++") or shutil.which("c++")
HEADERS = ("PadAwdlProto.h", "PadWifiAwdlCore.h", "PadWifiAwdlIoucRing.h",
           "PadWifiAwdlBridge.h", "PadWifiApple80211.h")
PATCHES = ("wifi/ShengEthernet.patch", "wifi/WifiNet.patch", "wifi/nw_mainline.patch",
           "wifi/nw_supplicant_frontend.patch")


def source(name):
    return (ROOT / name).read_text(encoding="utf-8")


# Exercise the actual builder-injected channel enumeration against a small wiphy.
# Only kernel data types and flag values are fixtures here.
HOST_CPP = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include "PadAwdlProto.h"
#include "PadWifiAwdlCore.h"
#include "PadWifiAwdlIoucRing.h"
#include "PadWifiAwdlBridge.h"
#include "PadWifiApple80211.h"
using namespace opd2404_awdl;

enum nl80211_band { NL80211_BAND_2GHZ, NL80211_BAND_5GHZ };
enum {
    IEEE80211_CHAN_DISABLED = 1, IEEE80211_CHAN_RADAR = 2, IEEE80211_CHAN_NO_IR = 4,
    IEEE80211_CHAN_INDOOR_ONLY = 8, IEEE80211_CHAN_NO_HT40PLUS = 16,
    IEEE80211_CHAN_NO_HT40MINUS = 32, IEEE80211_CHAN_NO_80MHZ = 64,
    IEEE80211_CHAN_NO_160MHZ = 128, IEEE80211_HT_CAP_SUP_WIDTH_20_40 = 2,
};
struct ieee80211_channel { int center_freq, flags; };
struct ieee80211_supported_band {
    ieee80211_channel *channels;
    int n_channels;
    struct { bool ht_supported; int cap; } ht_cap;
    struct { bool vht_supported; } vht_cap;
};
struct TestPhy { ieee80211_supported_band *bands[2]; };
struct TestHw { TestPhy *wiphy; };
TestHw *g_hw;

/* WIPHY_ENUMERATION */

void test_channels() {
    ieee80211_channel low[14]{}, high[27]{};
    for (int i = 0; i < 13; ++i) low[i].center_freq = 2412 + i * 5;
    low[13] = {2484, 0};
    int n = 0;
    for (int first : {36, 100, 149}) {
        const int end = first == 36 ? 64 : first == 100 ? 144 : 165;
        for (int ch = first; ch <= end; ch += 4) {
            int flags = ch >= 52 && ch <= 144 ? IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR : 0;
            if (ch > 128) flags |= IEEE80211_CHAN_NO_160MHZ;
            high[n++] = {5000 + 5 * ch, flags};
        }
    }
    assert(n == 25);
    high[25] = {5845, 0};
    high[26] = {5180, IEEE80211_CHAN_DISABLED};
    ieee80211_supported_band b2{low, 14, {true, 2}, {false}}, b5{high, 27, {true, 2}, {true}};
    TestPhy phy{{&b2, &b5}};
    TestHw hw{&phy};
    g_hw = &hw;
    uint16_t mhz[48]{};
    uint8_t widths[48]{}, info[OPD2404_WIFI_CHANNELS_INFO_BYTES]{};
    assert(opd2404_wifi_supported_freqs(mhz, widths, 48) == 38);
    assert(opd2404_wifi_fill_channels_info(info, sizeof(info) - 1, mhz, 38, widths) == 0);
    assert(opd2404_wifi_fill_channels_info(info, sizeof(info), mhz, 38, widths) == sizeof(info));
    assert(info[OPD2404_WIFI_CHINFO_COUNT_AT] == 38 && OPD2404_WIFI_CHINFO_BW160_AT == 0xc8e);
    opd2404_wifi_chan_record records[152]{};
    const auto count = opd2404_wifi_fill_supported_channels(records, 152, mhz, 38, widths);
    unsigned r = 0, dfs = 0, wide = 0;
    for (unsigned i = 0; i < 38; ++i) {
        unsigned ch = opd2404_wifi_freq_to_channel(mhz[i]);
        bool radar = ch >= 52 && ch <= 144, bw160 = ch >= 36 && ch <= 128;
        dfs += radar;
        wide += bw160;
        assert(info[OPD2404_WIFI_CHINFO_CHAN_AT + i] == ch);
        assert(info[OPD2404_WIFI_CHINFO_DFS_AT + i] == radar);
        assert(info[OPD2404_WIFI_CHINFO_PASSIVE_AT + i] == radar);
        assert(info[OPD2404_WIFI_CHINFO_BW160_AT + i] == bw160);
        auto *bitmap = info + OPD2404_WIFI_CHINFO_BITMAP_AT + 4 * i;
        assert(bool(bitmap[1] & 1) == radar && bool(bitmap[0] & 0x80) != radar);
        for (unsigned flag : {2u, 4u, 0x400u, 0x800u}) {
            if ((i < 13 && flag != 2) || (flag == 0x800 && !bw160)) continue;
            assert(r < count && records[r].channel == ch && (records[r].flags & flag));
            assert(bool(records[r].flags & 0x100) == radar);
            assert(bool(records[r].flags & 0x80) != radar);
            ++r;
        }
    }
    assert(dfs == 16 && wide == 16 && count == r);
    assert(opd2404_wifi_fill_supported_channels(records, 15, mhz, 38, widths) == 15);
    high[4].flags = IEEE80211_CHAN_DISABLED;
    assert(opd2404_wifi_supported_freqs(mhz, widths, 48) == 37);
    g_hw = nullptr;
}

void test_auth_rsn_caps() {
    uint8_t caps[23]{}, key[64];
    auto bit = [&](unsigned i) { return (caps[i / 8] >> (i % 8)) & 1; };
    for (bool awdl : {false, true}) {
        opd2404_wifi_caps_fill_awdl(caps, awdl);
        assert(bit(20) && bit(49) && bit(75) && bit(76) && !bit(72) && bit(32) == awdl);
    }
    memset(key, 'b', sizeof(key));
    char pass[65];
    uint32_t auth = 0, len = 0;
    for (auto mask : {0x40u, 0x1000u, 0x48u, 0x1008u}) {
        assert(!opd2404_wifi_validate_associate(1, mask, 4, 12, 10, key, &auth, pass, &len));
        assert(auth == 0x40 && len == 12 && !memcmp(pass, key, len));
        assert(opd2404_wifi_validate_associate(1, mask, 4, 64, 10, key, &auth, pass, &len) == EINVAL);
        assert(auth == 0 && len == 0 && !pass[0]);
        assert(opd2404_wifi_validate_associate(1, mask, 4, 32, 6, key, &auth, pass, &len) == EINVAL);
    }
    assert(!opd2404_wifi_validate_associate(1, 8, 4, 32, 6, key, &auth, pass, &len));
    assert(auth == 8 && len == 64);
    const uint8_t ies[] = {3, 1, 44, 48, 4, 1, 0, 0, 0, 61, 1, 44};
    assert(opd2404_wifi_find_rsn_ie(ies, sizeof(ies), &len) == ies + 3 && len == 6);
    for (unsigned end = 0; end < 9; ++end)
        assert(!opd2404_wifi_find_rsn_ie(ies, end, &len) && len == 0);
}

// Wire fixtures adapted from the OPD2515 host tests.
void test_vdev_guard_and_mac_country() {
    assert(isAllowedAwdlVdevType(kWmiVdevTypeAp));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeIbss));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeOcb));
    assert(!isAllowedAwdlVdevType(2u));

    const uint8_t en0[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    uint8_t awdl[6] = {};
    deriveAwdlMac(en0, awdl);
    assert(awdl[0] == 0xd6u && (awdl[0] & 0x03u) == 0x02u); // local unicast, distinct from en0
    assert(memcmp(awdl + 1, en0 + 1, 5u) == 0);

    uint8_t seq[16] = {};
    uint8_t pri = 0u, sec = 0u;
    fillCountryChanSeq("CN", seq, &pri, &sec);
    assert(pri == 149u && sec == 6u && seq[0] == 149u && seq[8] == 6u);
    {
        uint32_t priSlots = 0u, zeroSlots = 0u;
        for (uint32_t s = 0u; s < 16u; ++s) {
            if (seq[s] == 149u) priSlots++;
            else if (seq[s] == 0u) zeroSlots++;
        }
        assert(priSlots == 11u && zeroSlots == 4u); // Apple MCC-balanced 11/16 pri + 4/16 en0 MCC + slot 8 sec
    }
    assert(chanToFreqMhz(149u) == 5745u && freqMhzToChan(5745u) == 149u);
    assert(chanToFreqMhz(6u) == 2437u && freqMhzToChan(2437u) == 6u);
    assert(chanToFreqMhz(44u) == 5220u && freqMhzToChan(5220u) == 44u);

    fillCountryChanSeq("US", seq, &pri, &sec);
    assert(pri == 44u && sec == 149u);
    fillCountryChanSeq("DE", seq, &pri, &sec);
    assert(pri == 44u && sec == 6u);
}

void test_action_frame_roundtrip() {
    const uint8_t peerMac[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };

    AwdlBuildActionParams p{};
    p.subtype         = kAwdlSubtypePsf;
    p.srcMac          = peerMac;
    p.seq80211        = 42u;
    p.phyTxTimeUs     = 0x12345678u;
    p.targetTxTimeUs  = 0x12345600u;
    p.masterChan      = 149u;
    p.nextAwChan      = 149u;
    p.nextAwSeq       = 77u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);
    memcpy(p.topMaster, peerMac, 6u);
    p.topMasterMetric = 440u; // typical real Mac election metric
    p.selfMetric      = 440u;
    p.distToMaster    = 0u;
    p.masterCounter   = 5u;

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    assert(flen > 150u && flen < sizeof(frame));
    assert(isAwdlActionFrame80211(frame, flen));
    assert(memcmp(frame + 16u, kAwdlBssid, 6u) == 0);

    ParsedAwdlAction parsed{};
    AwdlDropCounters drops{};
    assert(parseAwdlActionBody(frame + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                               frame + 10u, frame + 16u, &parsed, &drops));
    assert(parsed.valid && parsed.subtype == kAwdlSubtypePsf && parsed.version == 0x10u);
    assert(parsed.phyTxTime == 0x12345678u && parsed.targetTxTime == 0x12345600u);
    assert(parsed.hasSyncParams && parsed.masterChan == 149u && parsed.nextAwSeq == 77u);
    assert(parsed.hasChanSeq && parsed.chanSeqEncoding == kChanEncOpClass);
    assert(parsed.chanSeq[0] == 149u && parsed.chanSeq[8] == 6u);
    assert(parsed.hasElection && parsed.topMasterMetric == 440u && parsed.selfMetric == 440u);
    assert(memcmp(parsed.topMaster, peerMac, 6u) == 0);
    assert(parsed.hasVersion && parsed.peerVer == 0x42u && parsed.devClass == 0x01u);
    assert(drops.afTruncTlv == 0u && drops.afBadOui == 0u);
    // Complete TLVs preceding a truncated tail are still usable, never parse the tail.
    assert(parseAwdlActionBody(frame + 24u, flen - 25u, peerMac, kAwdlBssid, &parsed, &drops));
    assert(drops.afTruncTlv == 1 && parsed.hasSyncParams);
    assert(!parseAwdlActionBody(frame + 24u, 15, peerMac, kAwdlBssid, &parsed, &drops));
    assert(drops.afShort == 1 && !parsed.valid);
}

void test_raw80211_ethernet_roundtrip() {
    // Build synthetic IPv6 ICMPv6 echo request Ethernet frame
    uint8_t eth[14 + 48] = {};
    const uint8_t da[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    const uint8_t sa[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    memcpy(eth + 0u, da, 6u);
    memcpy(eth + 6u, sa, 6u);
    eth[12] = 0x86u; eth[13] = 0xddu; // IPv6
    eth[14] = 0x60u; // IPv6 version 6
    for (uint32_t i = 15u; i < sizeof(eth); ++i) eth[i] = static_cast<uint8_t>(i ^ 0x5au);

    uint8_t raw[256] = {};
    AwdlDropCounters drops{};
    uint32_t rawLen = encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 123u, 9u, raw, sizeof(raw), &drops);
    assert(rawLen == kAwdlRawDataHdrLen + 48u);
    assert(raw[0] == 0x88u && raw[1] == 0x00u); // QoS Data, ToDS=0 FromDS=0
    assert(memcmp(raw + 16u, kAwdlBssid, 6u) == 0);
    assert(memcmp(raw + 26u, kAwdlLlcSnap, 8u) == 0);
    assert(raw[34] == 0x03u && raw[35] == 0x04u);

    uint8_t outEth[256] = {};
    uint32_t outLen = decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops);
    assert(outLen == sizeof(eth));
    assert(memcmp(outEth, eth, sizeof(eth)) == 0);

    // Non-AWDL LLC rejected with drop counter
    raw[30] = 0x99u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadLlc == 1u);

    // ToDS=1 infrastructure frame rejected
    raw[30] = kAwdlLlcSnap[4];
    raw[1] = 0x01u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadDs == 1u);
}

void test_tsf_clock_and_wrap() {
    AwdlTsfClock clk{};
    // Calibrate at TSF = 0x00000001_ffffff00 us (256 us before 32-bit wrap!)
    clk.calibrate(0x00000001ffffff00ULL, 1000000ULL, 19200000ULL);
    // +19200 ticks = +1000 us -> crosses 32-bit boundary to 0x00000002_000002e8
    uint64_t nowTsf = clk.nowTsfUs(1019200ULL);
    assert(nowTsf == 0x00000002000002e8ULL);

    // Reconstruct RX TSF from l32 just before and after wrap
    uint64_t rxBefore = AwdlTsfClock::reconstructRxTsf64(0xffffff80u, nowTsf);
    assert(rxBefore == 0x00000001ffffff80ULL);
    uint64_t rxAfter = AwdlTsfClock::reconstructRxTsf64(0x00000300u, nowTsf);
    assert(rxAfter == 0x0000000200000300ULL);

    uint8_t seq[16] = {};
    fillCountryChanSeq("CN", seq, nullptr, nullptr);
    assert(AwdlTsfClock::slotIndex(0ULL) == 0u);
    assert(AwdlTsfClock::activeChanForTsf(0ULL, seq, 149u) == 149u);
    assert(AwdlTsfClock::slotIndex(8ULL * kAwdlSlotUs) == 8u);
    assert(AwdlTsfClock::activeChanForTsf(8ULL * kAwdlSlotUs, seq, 149u) == 6u);
    clk.calibrate(5000, 1000000, 24000000);
    assert(clk.nowTsfUs(1024000) == 6000);
    clk.calibrate(5000, 1000000, 0);
    assert(!clk.calibrated && clk.nowTsfUs(1024000) == 0);
}

void test_election_and_lru_peer_table() {
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    assert(st.isMaster && st.topMasterMetric == 60u);

    // Peer 1 (metric 440) outranks self -> becomes topMaster, dist=1
    uint8_t mac1[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0x01 };
    AwdlBuildActionParams p{};
    p.srcMac = mac1;
    memcpy(p.topMaster, mac1, 6u);
    p.topMasterMetric = 440u;
    p.selfMetric = 440u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    bool wasNew = false;
    auto *e1 = st.onRxActionBody(frame + 24u, flen - 24u, mac1, kAwdlBssid, -32, 5745u, 5000000ULL, 1000u, nullptr, &wasNew);
    assert(e1 && wasNew && !st.isMaster && st.topMasterMetric == 440u && st.distToMaster == 1u);
    assert(memcmp(st.topMaster, mac1, 6u) == 0);

    // Overflow the 16-entry LRU peer table.
    for (uint32_t i = 2u; i <= 18u; ++i) {
        uint8_t pm[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, static_cast<uint8_t>(i) };
        p.srcMac = pm;
        memcpy(p.topMaster, pm, 6u);
        p.topMasterMetric = 100u + i;
        flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
        uint8_t evMac[6] = {};
        bool evicted = false;
        assert(st.onRxActionBody(frame + 24u, flen - 24u, pm, kAwdlBssid, -50, 5745u, 5000000ULL + i * 1000u,
                                 1000u + i * 100u, nullptr, nullptr, evMac, &evicted) != nullptr);
        if (i == 17u) {
            assert(evicted && memcmp(evMac, mac1, 6u) == 0); // oldest peer (mac1) evicted
        }
    }
    assert(st.activePeerCount() == kAwdlMaxPeers);
    assert(st.drops.peerTableEvict == 2u);
    // Now highest remaining peer is #18 (metric 118)
    assert(!st.isMaster && st.topMasterMetric == 118u);

    // Expire all peers after timeout -> election falls back cleanly to self
    uint8_t expired[kAwdlMaxPeers][6] = {};
    uint32_t nExp = st.expirePeers(100000u, kAwdlPeerTimeoutMs, expired, kAwdlMaxPeers);
    assert(nExp == kAwdlMaxPeers && st.activePeerCount() == 0u);
    assert(st.isMaster && memcmp(st.topMaster, selfMac, 6u) == 0);
}

void test_iouc_ring_and_core_ioctls() {
    // 1. Verify 64 KiB IOUC event pipe ring writer (48B meta, wrap padding, bad read_offset guard)
    static uint8_t ring[OPD_AWDL_IOUC_RING_BYTES];
    memset(ring, 0, sizeof(ring));
    volatile opd_awdl_iouc_ring_state rstate = { 0u, 0u };
    uint16_t seq = 0u;
    uint32_t avail = 1u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq,
                                    SHENG_A80211_EV_DRIVER_AVAILABLE, "awdl0",
                                    &avail, sizeof(avail), 123u, 456u) == 1);
    assert(seq == 1u && rstate.write_offset == 52u);
    opd_awdl_iouc_event_meta meta{};
    memcpy(&meta, ring, sizeof(meta));
    assert(meta.state == OPD_AWDL_IOUC_STATE_VALID && meta.event_code == SHENG_A80211_EV_DRIVER_AVAILABLE &&
           meta.payload_length == 4u && strcmp(meta.ifname, "awdl0") == 0);
    // Corrupted unaligned userspace read_offset must be safely rejected
    rstate.read_offset = 3u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq, 46u, "awdl0", &avail, 4u, 1u, 2u) == 0);

    rstate.write_offset = sizeof(ring) - 4;
    rstate.read_offset = 52;
    assert(!opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq, 48, "awdl0", &avail, 4, 1, 2));
    rstate.read_offset = 128;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq, 48, "awdl0", &avail, 4, 1, 2));
    assert(seq == 2 && rstate.write_offset == 52 && ring[sizeof(ring) - 4] == OPD_AWDL_IOUC_STATE_PAD);
    memcpy(&meta, ring, sizeof(meta));
    assert(meta.event_code == SHENG_A80211_EV_AWDL_AF_RX && meta.payload_length == 4);

    // 2. Verify PadWifiAwdlCore.h IOCTL dispatch + EV_AWDL_AF_RX + ND6ALT + sleep quiesce
    auto *core = new sheng_awdl_ioctl_state();
    const uint8_t primaryMac[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    sheng_awdl_state_init(core, primaryMac);
    assert(core->mac[0] == 0xd6u);

    struct MockOps {
        int cfgCalls = 0, sleepCalls = 0, linkUp = 0;
        opd_awdl_status st{};
    } mock;
    sheng_awdl_ops ops{};
    ops.ctx = &mock;
    ops.configure = [](void *c, int en, uint32_t mode, const uint8_t *) -> int {
        auto *m = static_cast<MockOps *>(c);
        m->cfgCalls++;
        m->st.enabled = en ? 1u : 0u;
        m->st.oper_mode = mode;
        return 0;
    };
    ops.status_get = [](void *c, opd_awdl_status *out) { *out = static_cast<MockOps *>(c)->st; };
    ops.sleep_quiesce = [](void *c) {
        auto *m = static_cast<MockOps *>(c);
        m->sleepCalls++;
        m->st.enabled = 0u;
    };
    ops.set_link = [](void *c, int up) { static_cast<MockOps *>(c)->linkUp = up; };
    const sheng_awdl_errnos errnos = { 22, 45 };

    // NAN IOCTLs must be rejected with EOPNOTSUPP (45)
    int32_t reqVal = 0;
    uint32_t outLen = 0u;
    assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, 270, &reqVal, &outLen, nullptr, 0u) == 45);

    uint8_t caps[23], expected[23];
    opd2404_wifi_caps_fill_awdl(expected, true);
    outLen = sizeof(caps);
    assert(!sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, SHENG_A80211_CARD_CAPS,
                                    &reqVal, &outLen, caps, sizeof(caps)));
    assert(outLen == sizeof(caps) && !memcmp(caps, expected, outLen));

    for (const char *cc : {"CN", "US", "JP", "SE"}) {
        uint8_t country[] = {1, 0, 0, 0, uint8_t(cc[0]), uint8_t(cc[1]), 0, 0};
        outLen = sizeof(country);
        assert(!sheng_awdl_handle_ioctl(core, &ops, &errnos, 1, 51, &reqVal, &outLen,
                                        country, sizeof(country)));
        uint8_t advertised[16], primary, secondary;
        fillCountryChanSeq(cc, advertised, &primary, &secondary);
        assert(!memcmp(core->chanseq, advertised, 16));
        assert(core->master_chan == primary && core->sec_master_chan == secondary);
    }
    // SYNC_ENABLED (117) SET=1 -> enables AWDL & link UP
    uint32_t syncBuf[3] = { 1u, 0u, 1u };
    outLen = sizeof(syncBuf);
    assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 1, SHENG_A80211_AWDL_SYNC_ENABLED,
                                   &reqVal, &outLen, reinterpret_cast<uint8_t *>(syncBuf), sizeof(syncBuf)) == 0);
    assert(mock.cfgCalls == 1 && mock.st.enabled == 1u && mock.linkUp == 1);

    // A pending vdev must not claim to be a synchronized master.
    mock.st.enabled = 0;
    outLen = 0;
    assert(!sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, 134, &reqVal, &outLen, nullptr, 0));
    assert(reqVal == 0);
    mock.st.enabled = mock.st.is_master = 1;
    assert(!sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, 134, &reqVal, &outLen, nullptr, 0));
    assert(reqVal == 2);

    // Synchronous sleep quiesce brings AWDL down immediately
    sheng_awdl_handle_sleep(core, &ops);
    assert(mock.sleepCalls == 1 && mock.st.enabled == 0u && mock.linkUp == 0);

    sheng_awdl_handle_wake(core, &ops);
    assert(!core->sleeping && core->power_on && !core->sync_enabled);
    sheng_awdl_handle_radio_power(core, &ops, 0);
    sheng_awdl_handle_wake(core, &ops);
    assert(!core->power_on && !core->sync_enabled);
    sheng_awdl_handle_radio_power(core, &ops, 1);

    // EV_AWDL_AF_RX (0x48B header + body)
    opd_awdl_action_meta am{};
    const uint8_t peer[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    memcpy(am.src_mac, peer, 6u);
    memcpy(am.bssid, kAwdlBssid, 6u);
    am.rssi_dbm = -32;
    am.subtype = 0x03u;
    am.freq_mhz = 5745u;
    am.rx_ts_us = 17467593ULL;
    const uint8_t afBody[20] = { 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00, 1,2,3,4,5,6,7,8, 0x15, 0x01, 0x00, 0x42 };
    uint8_t evOut[128] = {};
    size_t evOutLen = 0u;
    assert(sheng_awdl_build_af_rx_event(&am, afBody, sizeof(afBody), evOut, sizeof(evOut), &evOutLen) == 1);
    assert(evOutLen == 0x48u + sizeof(afBody));

    sheng_awdl_nodes nodes{};
    sheng_awdl_ops presence{};
    presence.ctx = &nodes;
    presence.presence_done = [](void *ctx, const uint8_t *mac) {
        sheng_awdl_nodes_ppp_done(static_cast<sheng_awdl_nodes *>(ctx), mac);
    };
    uint8_t msg[12] = {1};
    memcpy(msg + 4, peer, 6);
    auto report = [&](uint32_t bytes) {
        uint32_t size = bytes;
        return sheng_awdl_handle_ioctl(core, &presence, &errnos, 1, 415, &reqVal, &size, msg, bytes);
    };
    assert(report(11) == 22 && report(12) == 0 && report(12) == 0);
    sheng_awdl_node_event ev[2]{};
    assert(sheng_awdl_nodes_take_events(&nodes, ev, 2) == 1);
    assert(ev[0].kind == SHENG_AWDL_NODE_PRESENT && !memcmp(ev[0].mac, peer, 6));
    sheng_awdl_nodes_clear(&nodes);
    assert(sheng_awdl_nodes_take_events(&nodes, ev, 2) == 1 && ev[0].kind == SHENG_AWDL_NODE_ABSENT);
    delete core;
}

void test_continuity_service_allowlist_and_priority() {
    auto prio = [](const char *s) -> int {
        return sheng_awdl_svc_priority(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    auto allowed = [](const char *s) -> int {
        return sheng_awdl_svc_allowed(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    // Tier 1 core AirDrop (incl. AirDropNW _asquic._udp) / AirPlay / Rapport pairing services
    assert(prio("_airdrop._tcp.local") == 1 && allowed("_airdrop._tcp.local") == 1);
    assert(prio("_asquic._udp.local") == 1 && allowed("_asquic._udp.local") == 1);
    assert(prio("_airplay._tcp.local") == 1 && allowed("_airplay._tcp.local") == 1);
    assert(prio("_raop._tcp.local") == 1 && allowed("_raop._tcp.local") == 1);
    assert(prio("_appsvcprepair._tcp.local") == 1);
    assert(prio("_applicationservicepairing._tcp.local") == 1);
    // Tier 2 Continuity services over AWDL
    assert(prio("_companion-link._tcp.local") == 2 && allowed("_companion-link._tcp.local") == 1);
    assert(prio("_rdlink._tcp.local") == 2 && allowed("_rdlink._tcp.local") == 1);
    assert(prio("_remotepairing._tcp.local") == 2 && allowed("_remotepairing._tcp.local") == 1);
    assert(prio("_sidecar._tcp.local") == 2 && allowed("_sidecar._tcp.local") == 1);
    assert(prio("_continuity._tcp.local") == 2 && allowed("_continuity._tcp.local") == 1);
    // Non-Continuity LAN noise (and generic _quic) stays blocked on AWDL MIF frames
    assert(prio("_quic._udp.local") == 0 && allowed("_quic._udp.local") == 0);
    assert(prio("_http._tcp.local") == 0 && allowed("_http._tcp.local") == 0);
    assert(prio("_smb._tcp.local") == 0 && allowed("_smb._tcp.local") == 0);
    assert(prio("_printer._tcp.local") == 0 && allowed("_printer._tcp.local") == 0);

    // Verify Tier 1 (_airdrop & D2D-coded _asquic._udp PTR/SRV/TXT) is emitted ahead of Tier 2
    // (_companion-link) even when Tier 2 is queued first, with valid AWDL air compression & <= 1536B budget.
    struct sheng_awdl_ioctl_state st = {};
    const uint8_t parent[6] = {2, 3, 4, 5, 6, 7};
    sheng_awdl_state_init(&st, parent);
    sheng_awdl_ops handlers{};
    sheng_awdl_errnos errnos{22, 45};
    auto set_ioctl = [&](int code, uint8_t *data, uint32_t size) {
        int32_t value = 0;
        return sheng_awdl_handle_ioctl(&st, &handlers, &errnos, 1, code, &value, &size, data, size);
    };
    uint8_t params[44] = {1, 0, 0, 0, 0x34, 0x12};
    assert(!set_ioctl(119, params, sizeof(params)));
    auto push_raw_rr = [&](uint8_t rr, const char *name_wire, size_t nlen, const uint8_t *val_wire, size_t vlen) {
        // Exact IOCTL 120 0x02 TLV wire format parsed by sheng_awdl_svc_parse:
        // [type=0x02][tlv_len u16le][kl=nlen+2 u16le][name[nlen]][rr][0x01][vl u16le][frag=0 u16le][val[vl]]
        uint8_t rec[192] = {};
        const size_t kl = nlen + 2u;
        const size_t body = 2u + kl + 4u + vlen;
        assert(3u + body <= sizeof(rec));
        rec[0] = 0x02u;
        rec[1] = static_cast<uint8_t>(body & 0xffu);
        rec[2] = static_cast<uint8_t>(body >> 8);
        rec[3] = static_cast<uint8_t>(kl & 0xffu);
        rec[4] = static_cast<uint8_t>(kl >> 8);
        std::memcpy(rec + 5u, name_wire, nlen);
        rec[5u + nlen] = rr;
        rec[6u + nlen] = 0x01u;
        rec[7u + nlen] = static_cast<uint8_t>(vlen & 0xffu);
        rec[8u + nlen] = static_cast<uint8_t>(vlen >> 8);
        rec[9u + nlen] = 0u;
        rec[10u + nlen] = 0u;
        std::memcpy(rec + 11u + nlen, val_wire, vlen);
        uint8_t request[20+sizeof(rec)] = {1};
        request[16] = 3 + body;
        memcpy(request + 20, rec, 3 + body);
        assert(set_ioctl(120, request, 22 + body) == 22);
        assert(!set_ioctl(120, request, 23 + body));
    };
    auto push_raw_ptr = [&](const char *name_wire, size_t nlen, const char *val_wire, size_t vlen) {
        push_raw_rr(SHENG_AWDL_RR_PTR, name_wire, nlen, reinterpret_cast<const uint8_t *>(val_wire), vlen);
    };
    const char kCompName[] = "\x0f_companion-link\x04_tcp\x05local\x00";
    const char kCompVal[]  = "\x03opd\x0f_companion-link\x04_tcp\x05local\x00";
    const char kDropName[] = "\x08_airdrop\x04_tcp\x05local\x00";
    const char kDropVal[]  = "\x03opd\x08_airdrop\x04_tcp\x05local\x00";
    const char kHttpName[] = "\x05_http\x04_tcp\x05local\x00";
    const char kHttpVal[]  = "\x03opd\x05_http\x04_tcp\x05local\x00";
    // Real D2D-compressed _asquic._udp.local (0xc0 0x1c = _udp.local, 0xc0 0x11 = local)
    const char kAsquicPtrName[] = "\x07_asquic\xc0\x1c\x00";
    const char kAsquicPtrVal[]  = "\x04" "100d\x07_asquic\xc0\x1c\x00";
    const char kAsquicInstName[] = "\x04" "100d\x07_asquic\xc0\x1c\x00";
    // SRV rdata: priority=0, weight=0, port=59767 (0xe977 BE), target=\x03opd\xc0\x11\x00
    const uint8_t kAsquicSrvVal[] = { 0x00u, 0x00u, 0x00u, 0x00u, 0xe9u, 0x77u, 0x03u, 'o', 'p', 'd', 0xc0u, 0x11u, 0x00u };
    const uint8_t kAsquicTxtVal[] = { 0x00u };
    const char reverse[] = "\x01" "1\x03ip6\x04" "arpa\x00";
    const char host[] = "\x03opd\xc0\x11\x00";
    push_raw_ptr(reverse, sizeof(reverse)-1, host, sizeof(host)-1);
    push_raw_ptr(kCompName, sizeof(kCompName) - 1u, kCompVal, sizeof(kCompVal) - 1u);
    push_raw_ptr(kHttpName, sizeof(kHttpName) - 1u, kHttpVal, sizeof(kHttpVal) - 1u);
    push_raw_ptr(kDropName, sizeof(kDropName) - 1u, kDropVal, sizeof(kDropVal) - 1u);
    push_raw_ptr(kAsquicPtrName, sizeof(kAsquicPtrName) - 1u, kAsquicPtrVal, sizeof(kAsquicPtrVal) - 1u);
    push_raw_rr(SHENG_AWDL_RR_SRV, kAsquicInstName, sizeof(kAsquicInstName) - 1u, kAsquicSrvVal, sizeof(kAsquicSrvVal));
    push_raw_rr(SHENG_AWDL_RR_TXT, kAsquicInstName, sizeof(kAsquicInstName) - 1u, kAsquicTxtVal, sizeof(kAsquicTxtVal));

    struct Capture {
        uint8_t buf[sizeof(st.service_tlvs_scratch)];
        size_t len;
    } cap = {};
    struct sheng_awdl_ops ops = {};
    ops.ctx = &cap;
    ops.set_service_tlvs = [](void *c, const uint8_t *d, size_t n) -> int {
        auto *out = static_cast<Capture *>(c);
        if (d && n <= sizeof(out->buf)) {
            std::memcpy(out->buf, d, n);
            out->len = n;
        }
        return 0;
    };
    sheng_awdl_push_service_tlvs(&st, &ops);
    assert(cap.len > 12u && cap.len <= 1536u);
    assert(cap.buf[0] == 6 && rdLe16(cap.buf + 6) == 0x1234 + 7);
    const auto h = sheng_awdl_svc_crc8(reinterpret_cast<const uint8_t *>(kDropName), sizeof(kDropName)-1);
    const auto map = rdLe32(cap.buf + 8);
    assert(map & (1u << (h >> 3)));
    unsigned index = 12;
    for (unsigned i = 0; i < (h >> 3); ++i) index += (map >> i) & 1u;
    assert(index < cap.len && (cap.buf[index] & (1u << (h & 7))));
    const unsigned arpa = 3 + rdLe16(cap.buf + 1);
    const uint8_t expectedArpa[] = {0x10, 7, 0, 3, 3, 'o', 'p', 'd', 0xc0, 0x0c};
    assert(arpa + sizeof(expectedArpa) <= cap.len);
    assert(!memcmp(cap.buf + arpa, expectedArpa, sizeof(expectedArpa)));
    // Verify emitted buffer ends on an exact whole-TLV boundary
    size_t walk = 0u;
    while (walk + 3u <= cap.len) {
        uint16_t tl = static_cast<uint16_t>(cap.buf[walk + 1u] | (static_cast<uint16_t>(cap.buf[walk + 2u]) << 8));
        assert(walk + 3u + tl <= cap.len);
        walk += 3u + tl;
    }
    assert(walk == cap.len);
    auto find_bytes = [&](const uint8_t *needle, size_t nlen) -> size_t {
        for (size_t i = 0u; i + nlen <= cap.len; ++i) {
            if (std::memcmp(cap.buf + i, needle, nlen) == 0) return i;
        }
        return static_cast<size_t>(-1);
    };
    // _airdrop._tcp.local -> 0xc0 0x07; _asquic._udp.local -> \x07_asquic\xc0\x0b; SRV target -> \x03opd\xc0\x0c
    const uint8_t kAirdropCompressed[2] = { 0xc0u, 0x07u };
    const uint8_t kAsquicCompressed[]   = { 0x07u, '_', 'a', 's', 'q', 'u', 'i', 'c', 0xc0u, 0x0bu };
    const uint8_t kAsquicSrvTarget[]    = { 0xe9u, 0x77u, 0x03u, 'o', 'p', 'd', 0xc0u, 0x0cu };
    const size_t pos_drop   = find_bytes(kAirdropCompressed, 2u);
    const size_t pos_asquic = find_bytes(kAsquicCompressed, sizeof(kAsquicCompressed));
    const size_t pos_srv    = find_bytes(kAsquicSrvTarget, sizeof(kAsquicSrvTarget));
    const size_t pos_comp   = find_bytes(reinterpret_cast<const uint8_t *>("companion-link"), 14u);
    const size_t pos_http   = find_bytes(reinterpret_cast<const uint8_t *>("_http"), 5u);
    assert(pos_drop != static_cast<size_t>(-1));
    assert(pos_asquic != static_cast<size_t>(-1));
    assert(pos_srv != static_cast<size_t>(-1));
    assert(pos_comp != static_cast<size_t>(-1));
    assert(pos_http == static_cast<size_t>(-1));
    assert(pos_drop < pos_comp);   // Tier 1 AirDrop strictly precedes Tier 2 companion-link
    assert(pos_asquic < pos_comp); // Tier 1 AirDropNW _asquic strictly precedes Tier 2 companion-link
}

int main() {
    test_channels();
    test_auth_rsn_caps();
    test_vdev_guard_and_mac_country();
    test_action_frame_roundtrip();
    test_raw80211_ethernet_roundtrip();
    test_tsf_clock_and_wrap();
    test_election_and_lru_peer_table();
    test_iouc_ring_and_core_ioctls();
    test_continuity_service_allowlist_and_priority();
    assert(sheng_awdl_svc_crc8(reinterpret_cast<const uint8_t *>("123456789"), 9) == 0xf4);
}
"""


class PadAwdlTests(unittest.TestCase):
    @unittest.skipUnless(CXX, "需要 C++17 编译器")
    def test_headers_and_wire_roundtrips(self):
        flags = [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(ROOT / "package")]
        tree = ast.parse(source("scripts/build_pad_ath12k.py"))
        tail = next(ast.literal_eval(stmt.value) for stmt in tree.body if isinstance(stmt, ast.Assign)
                    and getattr(stmt.targets[0], "id", "") == "new_link_state_tail")
        enum = tail[tail.index("unsigned opd2404_wifi_supported_freqs("):tail.index("void opd2404_wifi_phy_reset(")]
        with tempfile.TemporaryDirectory() as td:
            file = Path(td) / "awdl.cpp"
            exe = Path(td) / "awdl.exe"
            for header in HEADERS:
                with self.subTest(header=header):
                    file.write_text(f'#include "{header}"\n', encoding="utf-8")
                    subprocess.run([*flags, "-fsyntax-only", str(file)], check=True)
            file.write_text(HOST_CPP.replace("/* WIPHY_ENUMERATION */", enum), encoding="utf-8")
            subprocess.run([*flags, str(file), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True, cwd=td)

    @unittest.skipUnless(CXX, "需要 C++17 编译器")
    def test_channel_queue_and_busy(self):
        driver = source("package/PadWifiAwdl.cpp")
        code = r"""
#include <cassert>
#include <cerrno>
#include "PadAwdlProto.h"
#include "PadWifiAwdlCore.h"
#include "PadWifiAwdlBridge.h"
using namespace opd2404_awdl;
""" + driver[driver.index("constexpr unsigned kQueueSlots"):driver.index("IOSimpleLock *gRxLock;")] + r"""
int gAwdlLock;
void IOLockLock(int) {}
void IOLockUnlock(int) {}
bool radioWanted() { return true; }
uint64_t counterTicks() { return 1; }
AwdlEngineState gEngine{};
sheng_awdl_ioctl_state coreState{}, *gAwdlState = &coreState;
uint32_t gFrequency = 2437;
bool busy;
int sent;
int opd2404_ath12k_awdl_peer(const uint8_t *, int) { return 0; }
int opd2404_ath12k_awdl_tx(const uint8_t *, size_t, uint32_t freq) {
    assert(freq == gFrequency);
    ++sent;
    return busy ? -EBUSY : 0;
}
""" + driver[driver.index("void transmitFrames("):driver.index("} // namespace", driver.index("void transmitFrames("))] + r"""
int main() {
    static RadioBuffers buf{};
    gRadio = &buf;
    gEngine.clock.cntfrqHz = 100;
    for (unsigned freq : {5745u, 2437u}) {
        auto *f = buf.tx.reserve();
        f->kind = FrameKind::Action;
        f->freq = freq;
        f->dst[0] = 1;
        f->len = 16;
    }
    transmitFrames(0, 6);
    assert(sent == 1 && buf.tx.count == 1 && buf.tx.slots[buf.tx.head].freq == 5745);
    gFrequency = 5745;
    busy = true;
    transmitFrames(0, 149);
    assert(sent == 2 && buf.tx.count == 1);
    busy = false;
    transmitFrames(0, 149);
    assert(sent == 3 && !buf.tx.count);
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "queue"
            subprocess.run([CXX, "-std=c++17", "-include", "initializer_list", "-I", str(ROOT / "package"),
                            "-x", "c++", "-", "-o", str(exe)], input=code, text=True, check=True)
            subprocess.run([str(exe)], cwd=td, check=True)

    def test_patch_integrity_and_registration(self):
        for name in PATCHES:
            with self.subTest(patch=name):
                path = ROOT / "patches" / name
                _verify_unified_diff_hunks(path)
                if shutil.which("git"):
                    subprocess.run(["git", "apply", "--numstat", str(path)],
                                   cwd=tempfile.gettempdir(), stdout=subprocess.PIPE, check=True)
        main = source("patches/xnu/series").splitlines()
        edge = source("patches/xnu/edge-series").splitlines()
        self.assertEqual(edge.count("opd2404-builtin-boot-args.patch"), 1)
        self.assertNotIn("opd2404-builtin-boot-args.patch", main)
        kernel = source("package/KernelSupport.c")
        self.assertNotIn('" awdl=1"', kernel)
        self.assertIn("opd2404_wifi_ps", kernel)

    def test_ath12k_and_awdl_lifecycle(self):
        for builder in ("ath12k", "display", "source_storage", "wifi_addon"):
            ast.parse(source(f"scripts/build_pad_{builder}.py"))
        ath = source("scripts/build_pad_ath12k.py")
        for marker in ("WMI_SET_CURRENT_COUNTRY_CMDID", "IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR",
                       "WIPHY_FLAG_PS_ON_BY_DEFAULT", "dynamic_ps_timeout = 200",
                       "opd2404_wifi_set_ps_policy(int awake)", "RATE_INFO_FLAGS_HE_MCS",
                       "WMI_VDEV_TSF_REPORT_EVENTID", "WMI_MGMT_RX_EVENTID", "WMI_OFFCHAN_DATA_TX_SEND_CMDID",
                       "PAD_AWDL_VDEV 1u", '#include "ath12k_awdl.c"', "WMI_VDEV_TYPE_AP",
                       "ATH12K_FLAG_RAW_MODE"):
            self.assertIn(marker, ath)
        ps_patch = source("patches/wifi/module/30-power-save.patch")
        self.assertIn("saving.wanted && !saving.given_up && !READ_ONCE(opd2404_awdl_awake)", ps_patch)
        self.assertIn("int opd2404_wifi_set_ps_policy(int awake)", ps_patch)
        self.assertIn("int err = saving_apply();", ps_patch)
        self.assertIn("if (awake && !err && READ_ONCE(opd2404_ps_programmed)) return -EAGAIN;", ps_patch)
        runtime = source("package/PadWifiRuntime.cpp")
        self.assertRegex(runtime, r"opd2404_wifi_awdl_sleep_quiesce\(true\);[\s\S]{0,600}msiSuspendAndMask\(\)[\s\S]{0,1400}nw_wifi_stop\(\)")
        self.assertRegex(runtime, r"opd2404_wifi_awdl_sleep_quiesce\(false\);[\s\S]{0,600}msiSuspendAndMask\(\)[\s\S]{0,1400}nw_wifi_stop\(\)")
        self.assertIn("opd2404_wifi_awdl_wake()", runtime)
        self.assertIn("opd2404_wifi_awdl_step(pNow())", runtime)
        self.assertLess(runtime.index("nw_wifi_restarts(&restarting)"), runtime.index("opd2404_wifi_awdl_step(pNow())"))
        self.assertIn("resetAwdl = opd2404_wifi_awdl_running()", runtime)
        self.assertIn("controlSession && !restartSince", runtime)
        self.assertIn("opd2404_country_requested", ath)
        self.assertIn("err = pad_awdl_stop_locked(ar);", ath)
        self.assertIn("PadWifiAwdl.cpp", source("scripts/build_pad_source_storage.py"))
        proto = source("package/PadAwdlProto.h")
        self.assertIn("cntfrq_el0", proto)
        self.assertNotIn("19200000", proto)
        self.assertNotIn("24000000", proto)
        driver = source("package/PadWifiAwdl.cpp")
        for suffix in ("start", "stop", "tx", "peer", "rx", "tsf"):
            symbol = "opd2404_ath12k_awdl_" + suffix
            self.assertIn("'_" + symbol + "'", ath)
            self.assertIn(symbol + "(", driver)
        self.assertIn("ifnet_notice_node_presence(", driver)
        self.assertIn("if (code != SHENG_A80211_EV_AWDL_AF_RX)", driver)
        self.assertIn("opd2404_ethernet_awdl_post_event(code, payload, length)", driver)

    def test_control_plane_and_supplicant(self):
        sheng, wifi, mainline, supplicant = [source("patches/" + name) for name in PATCHES[:4]]
        for marker in ("IO80211P2PInterface", "AirLink", "0x003e0000", "ifnet_set_eflags",
                       "rapportd", "opd_awdl_iouc_ring_write", "opd2404_wifi_awdl_on_mac_changed"):
            self.assertIn(marker, sheng)
        for marker in ("kOpdWifiVirtualIfCreate", "kOpdWifiVirtualIfDelete", "kOpdWifiGatewayAddress",
                       "opd2404_wifi_find_rsn_ie", "opd2404_wifi_caps_fill_awdl", "opd2404_ethernet_publish_ready()"):
            self.assertIn(marker, wifi)
        # en0 必须先发布并等待 ifnet 与 gWifiNetReady 就绪，释放 WifiOperation 锁后再启动并发布 awdl0
        start_fn = wifi[wifi.index("void sheng_wifi_net_start("):wifi.index("extern \"C\" int opd2404_wifi_get_power_explicit")]
        first_pub = start_fn.index("opd2404_ethernet_publish_ready()")
        last_pub = start_fn.rindex("opd2404_ethernet_publish_ready()")
        ifnet_pos = start_fn.index("gIf = sheng_ethernet_ifnet();")
        ready_pos = start_fn.index("__atomic_store_n(&gWifiNetReady, 1, __ATOMIC_RELEASE);")
        awdl_start_pos = start_fn.index("opd2404_wifi_awdl_start(mac);")
        self.assertLess(first_pub, ifnet_pos)
        self.assertLess(ifnet_pos, ready_pos)
        self.assertLess(ready_pos, awdl_start_pos)
        self.assertLess(awdl_start_pos, last_pub)
        # awdl0 IOCTL 分发须校验 en0 主接口就绪状态，防止睡眠/启动竞态下误放行
        awdl_driver = source("package/PadWifiAwdl.cpp")
        self.assertIn("int  opd2404_wifi_get_ready(void) __attribute__((weak_import));", awdl_driver)
        self.assertIn("if (opd2404_wifi_get_ready && !opd2404_wifi_get_ready()) return ENETDOWN;", awdl_driver)
        # PadWifiRuntime 快速重试 en0 attach 且钳制 waitForRadio 等待上限
        runtime = source("package/PadWifiRuntime.cpp")
        self.assertIn("constexpr uint64_t kNetAttachFastMs = 25;", runtime)
        self.assertIn("constexpr unsigned kNetAttachFastLimit = 40;", runtime)
        self.assertIn("constexpr uint64_t kNetAttachSlowMs = 500;", runtime)
        self.assertIn("published && controlSession && !netAttached && nextNetAttachAt && maxMs > kNetAttachFastMs", runtime)
        for selector in (0, 1, 2, 3, 4, 5, 7):
            self.assertIn(f"case {selector}:", sheng)
        self.assertIn("opd2404_wifi_assoc_info(st.bssid", wifi)
        self.assertIn("akm == WLAN_AKM_SUITE_SAE ? 0x0040u", mainline)
        self.assertIn("cfg80211_find_elem(WLAN_EID_RSN", mainline)
        self.assertIn("WLAN_EID_DS_PARAMS", mainline)
        self.assertIn("WLAN_EID_HT_OPERATION", mainline)
        self.assertIn("0x0040u | 0x1000u", mainline)
        self.assertIn("SAE WPA-PSK WPA-PSK-SHA256", supplicant)
        self.assertIn("ieee80211w 1", supplicant)
        self.assertIn(r"ap_scan=1\nsae_pwe=2\npmf=1\n", source("scripts/build_pad_wifi_addon.py"))


if __name__ == "__main__":
    unittest.main()
