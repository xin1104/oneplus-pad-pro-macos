# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host C++ regression tests for UCSI kUcsiFailed recovery and DP AltMode physical-gen gating.

Covers two real-device single-cable USB-C DP + Hub failures:
1. Upstream SET_UOR(DFP) timing out on kUcsiCciBusy permanently wedging QcomUcsi in
   kUcsiFailed (st=12), freezing autoRole() in kRoleDevice and blocking xHCI for
   subsequently attached single-cable monitors/hubs.
2. PadPmicGlink DeferredAltmode using gBoardUcsiGen (which bumps on same-cable PD
   role/AltMode bit transitions) instead of physical connection_generation, falsely
   wiping an active DP AltMode route to svid=0 on boot.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
USB_SRC = (ROOT / "package/PadUsbDwc3.cpp").read_text(encoding="utf-8")
PMIC_SRC = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
CXX = os.environ.get("CXX", "c++")


def _compiler_is_clang(compiler: str) -> bool:
    try:
        out = subprocess.check_output([compiler, "--version"], text=True, stderr=subprocess.STDOUT)
        return "clang" in out.lower()
    except (OSError, subprocess.CalledProcessError):
        return False


def _address_warn_flags(compiler: str) -> list[str]:
    flags = ["-Wno-address"]
    if _compiler_is_clang(compiler):
        flags.append("-Wno-pointer-bool-conversion")
    return flags


def extract_section(source: str, start: str, end: str) -> str:
    a = source.index(start)
    b = source.index(end, a + len(start))
    return source[a:b]


# Minimal faithful subset of QcomUcsi.h matching UniXNU-sm8550-common so the test runs
# offline in CI without requiring external feed checkouts.
QCOM_UCSI_EMBED = r"""
#include <cassert>
#include <cstdint>
#include <cstring>

#define QCOM_UCSI_OWNER 32779u
#define QCOM_UCSI_V2_BUFFER 528u
enum {kUcsiOpRead = 0x11, kUcsiOpWrite = 0x12, kUcsiOpNotify = 0x13};
enum {kUcsiOffVersion = 0, kUcsiOffCci = 4, kUcsiOffControl = 8, kUcsiOffMessageIn = 16};
enum : uint32_t {
    kUcsiCciResetComplete = 1u << 27,
    kUcsiCciBusy = 1u << 28,
    kUcsiCciAckComplete = 1u << 29,
    kUcsiCciError = 1u << 30,
    kUcsiCciCommandComplete = 1u << 31
};
static const uint64_t kUcsiReset = 0x01, kUcsiClearReset = 0x05, kUcsiEnableAll = 0x05ull | 0xdbe70000ull,
                      kUcsiStatus = 0x12ull | 1ull << 16, kUcsiAckCommand = 0x04ull | 1ull << 17,
                      kUcsiAckChange = 0x04ull | 1ull << 16,
                      kUcsiDataHost = 0x09ull | 1ull << 16 | 1ull << 23 | 1ull << 25;
enum QcomUcsiState {
    kUcsiIdleOff, kUcsiFirstRead, kUcsiClearing, kUcsiResetting, kUcsiEnabling, kUcsiAckEnable,
    kUcsiAskStatus, kUcsiAckStatus, kUcsiAckChangeSent, kUcsiReady,
    kUcsiSetDataHost, kUcsiAckDataHost, kUcsiFailed
};
enum {kUcsiPartnerDfp = 1, kUcsiPartnerUfp = 2, kUcsiPartnerCableUfp = 4};
enum {kUcsiPollMs = 20, kUcsiPollsPerCommand = 250};
struct QcomUcsi {
    int state;
    uint32_t buffer_bytes, version, cci, status, polls, polling, changes, errors, connection_generation;
    int change_pending, change_read;
    int connected, partner, usb, status_valid;
    int data_host_requested, data_host_error, connect_change_latched;
};
static inline void ucsi_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline uint32_t ucsi_get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint32_t ucsi_read_request(uint8_t *out) {
    ucsi_put32(out, QCOM_UCSI_OWNER); ucsi_put32(out + 4, 1); ucsi_put32(out + 8, kUcsiOpRead);
    return 12;
}
static inline uint32_t ucsi_write_request(const struct QcomUcsi *u, uint8_t *out, uint64_t control) {
    memset(out, 0, 12 + u->buffer_bytes + 4);
    ucsi_put32(out, QCOM_UCSI_OWNER); ucsi_put32(out + 4, 1); ucsi_put32(out + 8, kUcsiOpWrite);
    ucsi_put32(out + 12 + kUcsiOffControl, (uint32_t)control);
    ucsi_put32(out + 12 + kUcsiOffControl + 4, (uint32_t)(control >> 32));
    return 12 + u->buffer_bytes + 4;
}
static inline uint32_t ucsi_start(struct QcomUcsi *u, uint8_t *out) {
    memset(u, 0, sizeof *u);
    u->state = kUcsiFirstRead;
    return ucsi_read_request(out);
}
static inline uint32_t ucsi_command(struct QcomUcsi *u, int state, uint8_t *out, uint64_t control) {
    u->state = state; u->polls = 0; u->polling = 0;
    return ucsi_write_request(u, out, control);
}
static inline uint32_t ucsi_advance(struct QcomUcsi *u, uint8_t *out, const uint8_t *buffer) {
    const uint32_t cci = ucsi_get32(buffer + kUcsiOffCci);
    u->cci = cci;
    if (!u->version) u->version = ucsi_get32(buffer + kUcsiOffVersion) & 0xffffu;
    if (cci & kUcsiCciBusy) {u->polling = u->state != kUcsiReady; return 0;}
    if (((cci >> 1) & 0x7fu) && !u->change_read && u->state >= kUcsiAskStatus) u->change_pending = 1;
    switch (u->state) {
    case kUcsiFirstRead:
        if (cci & kUcsiCciResetComplete) return ucsi_command(u, kUcsiClearing, out, kUcsiClearReset);
        return ucsi_command(u, kUcsiResetting, out, kUcsiReset);
    case kUcsiClearing:
        if (cci & kUcsiCciCommandComplete) return ucsi_command(u, kUcsiResetting, out, kUcsiReset);
        break;
    case kUcsiResetting:
        if (cci & kUcsiCciResetComplete) return ucsi_command(u, kUcsiEnabling, out, kUcsiEnableAll);
        break;
    case kUcsiEnabling:
        if (cci & (kUcsiCciCommandComplete | kUcsiCciError)) return ucsi_command(u, kUcsiAckEnable, out, kUcsiAckCommand);
        break;
    case kUcsiAckEnable:
        if (cci & kUcsiCciAckComplete) return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);
        break;
    case kUcsiAskStatus:
        if (cci & kUcsiCciError) {u->errors++; return ucsi_command(u, kUcsiAckStatus, out, kUcsiAckCommand);}
        if (cci & kUcsiCciCommandComplete) {
            const uint32_t status = ucsi_get32(buffer + kUcsiOffMessageIn);
            const int connected = (status >> 19) & 1;
            const int connect_change = (status >> 14) & 1;
            if (!u->status_valid || connected != u->connected || (connect_change && !u->connect_change_latched)) {
                u->connection_generation++;
                u->data_host_requested = u->data_host_error = 0;
            }
            if (connect_change) u->connect_change_latched = 1;
            u->status = status;
            u->connected = connected;
            u->usb = (status >> 21) & 1;
            u->partner = (int)(status >> 29);
            u->status_valid = 1;
            if (!u->connected) {u->data_host_requested = 0; u->data_host_error = 0;}
            return ucsi_command(u, kUcsiAckStatus, out, kUcsiAckCommand);
        }
        break;
    case kUcsiAckStatus:
        if (cci & kUcsiCciAckComplete) {
            if (u->change_read) {u->change_read = 0; u->changes++; return ucsi_command(u, kUcsiAckChangeSent, out, kUcsiAckChange);}
            if (u->change_pending) {u->change_pending = 0; u->change_read = 1; return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);}
            u->state = kUcsiReady; u->polling = 0;
            return 0;
        }
        break;
    case kUcsiAckChangeSent:
        if (cci & kUcsiCciAckComplete) {
            u->connect_change_latched = 0;
            if (u->change_pending) {u->change_pending = 0; u->change_read = 1; return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);}
            u->state = kUcsiReady; u->polling = 0;
            return 0;
        }
        break;
    case kUcsiReady:
        if (u->change_pending) {u->change_pending = 0; u->change_read = 1; return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);}
        return 0;
    case kUcsiSetDataHost:
        if (cci & (kUcsiCciCommandComplete | kUcsiCciError)) {
            if (cci & kUcsiCciError) {u->errors++; u->data_host_error = 1;}
            return ucsi_command(u, kUcsiAckDataHost, out, kUcsiAckCommand);
        }
        break;
    case kUcsiAckDataHost:
        if (cci & kUcsiCciAckComplete) return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);
        break;
    default:
        return 0;
    }
    u->polling = 1;
    return 0;
}
static inline uint32_t ucsi_receive(struct QcomUcsi *u, const uint8_t *data, uint32_t length, uint8_t *out) {
    if (length < 12 || ucsi_get32(data) != QCOM_UCSI_OWNER || u->state == kUcsiIdleOff || u->state == kUcsiFailed) return 0;
    const uint32_t opcode = ucsi_get32(data + 8);
    if (opcode == kUcsiOpNotify) return ucsi_read_request(out);
    if (opcode == kUcsiOpWrite) return ucsi_read_request(out);
    if (opcode != kUcsiOpRead || length < 16 + 48) return 0;
    const uint32_t bytes = length - 16;
    if (bytes != 48 && bytes != QCOM_UCSI_V2_BUFFER) return 0;
    u->buffer_bytes = bytes;
    return ucsi_advance(u, out, data + 12);
}
static inline uint32_t ucsi_tick(struct QcomUcsi *u, uint8_t *out) {
    if (!u->polling) return 0;
    if (++u->polls > kUcsiPollsPerCommand) {u->state = kUcsiFailed; u->polling = 0; return 0;}
    u->polling = 0;
    return ucsi_read_request(out);
}
static inline uint32_t ucsi_request_data_host(struct QcomUcsi *u, uint8_t *out) {
    if (u->state != kUcsiReady || !u->connected || u->data_host_requested || u->data_host_error ||
        ((u->status >> 16) & 7) != 3 || u->partner != kUcsiPartnerDfp) return 0;
    u->data_host_requested = 1;
    return ucsi_command(u, kUcsiSetDataHost, out, kUcsiDataHost);
}
static inline int ucsi_data_host(const struct QcomUcsi *u) {
    if (u->state == kUcsiFailed || u->data_host_error) return -95;
    if (!u->status_valid || u->state != kUcsiReady) return 0;
    if (!u->connected) return -107;
    return u->partner == kUcsiPartnerUfp ? 1 : 0;
}
"""


class UsbUcsiRecoveryAndAltmodeTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_ucsi_busy_timeout_recovers_and_rolebits_preserve_dp_altmode(self):
        usb_auto_role = extract_section(USB_SRC, "static int autoRole(", "static void cableChanged()")
        usb_ucsi = extract_section(
            USB_SRC,
            "static bool gUcsiSuppressDataHost = false;",
            'extern "C" bool qcom_ucsi_ready(',
        )
        pmic_deferred = extract_section(PMIC_SRC, "struct DeferredAltmode {", "struct Session {")
        pmic_alt = extract_section(
            PMIC_SRC,
            "static bool portReady()",
            "// The official oplus_ap_init_adsp_gague",
        )
        pmic_rx_ucsi = extract_section(
            PMIC_SRC,
            "            uint32_t gen = 0, status = 0;\n            if (qcom_ucsi_connection",
            "            if (s->pumpAttempt) {",
        )

        harness = (
            QCOM_UCSI_EMBED
            + r"""
enum Role { kRoleNone = 0, kRoleDevice = 1, kRoleHost = 2 };
enum PortRefresh : uint32_t { kCurrent, kNeedStatus, kReadingStatus, kAckingStatus };
static QcomUcsi gUcsi{};
static bool gM1Detached = false;
static uint32_t native_usb_stats[54] = {};
static uint32_t gRoleEpoch = 0;
static int gOrientation = -1;
static uint32_t gRefresh = kCurrent;
static bool gConnectionChanging = false;
static bool gUsbBlocked = false;
static bool gSleeping = false;
static int gLastCableRole = kRoleNone;
static int gCableChangedCalls = 0;
static bool gVbus = true;
static bool gBoost = false;

static bool opd2404_system_sleep_in_progress() { return gSleeping; }
"""
            + usb_auto_role
            + r"""
static void cableChanged() {
    ++gCableChangedCalls;
    gLastCableRole = autoRole(gUcsi.status_valid, gUcsi.status, gBoost, gVbus);
}
"""
            + usb_ucsi
            + r"""
static bool gPortReady = true;
extern "C" bool opd2404_usb_port_ready() { return gPortReady; }

static int gDpNotifyCalls = 0;
static int gDpClearCalls = 0;
static uint16_t gDpLastSvid = 0;
static uint32_t gDpLastW2 = 0;
static int gDwcAltCalls = 0;
static int gOtgPortChanges = 0;

static void qcom_dwc3_altmode(uint16_t, uint8_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t, uint32_t) {
    ++gDwcAltCalls;
}
static void opd2404_dp_altmode_notify(uint16_t svid, uint8_t, uint8_t, uint8_t,
                                      uint32_t, uint32_t, uint32_t w2, uint32_t) {
    ++gDpNotifyCalls;
    gDpLastSvid = svid;
    gDpLastW2 = w2;
    if (svid == 0) ++gDpClearCalls;
}
static void qcom_dwc3_orientation(int, uint32_t) {}
static void qcom_dwc3_otg_hint(int) {}

"""
            + pmic_deferred
            + r"""
struct Session {
    DeferredAltmode alt;
    uint32_t altmodeRxCount;
    uint32_t altmodeAckPort;
    uint32_t altmodeNeedAck;
    bool altmodeNeedEnable;
    bool changed;
    uint32_t lastUcsiGen, lastUcsiStatus, lastUcsiPhysGen;
    struct { int otgRequested, otgConfirmed; } chg;
};
static bool otgSource(uint32_t status) {
    const unsigned partner = status >> 29;
    return (status & (3u << 19)) == (3u << 19) && (partner == 0 || partner == 2 || partner == 4);
}
static void otgPortChanged(Session *) { ++gOtgPortChanges; }
"""
            + pmic_alt
            + r"""
static void runPmicUcsiPostReceive(Session *s) {
"""
            + pmic_rx_ucsi
            + r"""
}

// Simulated Qualcomm PMIC GLINK UCSI PPM supporting BUSY hang on SET_UOR + PPM_RESET recovery.
struct FakePpm {
    uint32_t status = 0;
    uint32_t cci = 0;
    bool hangSetUor = false;
    bool stuckBusy = false;
    bool pendingNotify = false;
    int resetCount = 0;

    uint32_t feed(const uint8_t *tx, uint32_t txLen, uint8_t *rx) {
        assert(txLen >= 12);
        const uint32_t op = ucsi_get32(tx + 8);
        memset(rx, 0, 12 + 48 + 4);
        ucsi_put32(rx, QCOM_UCSI_OWNER);
        ucsi_put32(rx + 4, 1);
        ucsi_put32(rx + 8, op);
        if (op == kUcsiOpWrite) {
            const uint32_t lo = ucsi_get32(tx + 12 + kUcsiOffControl);
            const uint8_t cmd = lo & 0xffu;
            if (cmd == 0x01u) { // PPM_RESET MUST abort BUSY per UCSI 1.2 spec
                ++resetCount;
                stuckBusy = false;
                cci = kUcsiCciResetComplete;
            } else if (stuckBusy) {
                cci = kUcsiCciBusy;
            } else if (cmd == 0x05u) {
                cci = kUcsiCciCommandComplete;
            } else if (cmd == 0x04u) {
                if (lo & (1u << 16)) pendingNotify = false;
                cci = kUcsiCciAckComplete;
            } else if (cmd == 0x12u) {
                cci = kUcsiCciCommandComplete | (pendingNotify ? (1u << 1) : 0u);
            } else if (cmd == 0x09u) { // SET_UOR
                if (hangSetUor) {
                    stuckBusy = true;
                    cci = kUcsiCciBusy;
                } else {
                    cci = kUcsiCciCommandComplete;
                }
            }
            return 16;
        }
        if (op == kUcsiOpRead) {
            ucsi_put32(rx + 12 + kUcsiOffVersion, 0x0110u);
            ucsi_put32(rx + 12 + kUcsiOffCci, stuckBusy ? kUcsiCciBusy : cci);
            ucsi_put32(rx + 12 + kUcsiOffMessageIn, status);
            return 12 + 48 + 4;
        }
        assert(false);
        return 0;
    }
};

static void pumpUcsi(FakePpm &ppm, Session &s, uint8_t *tx, uint32_t txLen) {
    uint8_t rx[128];
    int guard = 0;
    while (txLen > 0) {
        assert(++guard < 64);
        const uint32_t rxLen = ppm.feed(tx, txLen, rx);
        txLen = qcom_ucsi_receive(rx, rxLen, tx);
        runPmicUcsiPostReceive(&s);
        deliverAltmode(&s, true);
    }
}

static void sendNotify(FakePpm &ppm, Session &s, uint32_t newStatus) {
    ppm.status = newStatus;
    ppm.pendingNotify = true;
    ppm.cci = (1u << 1); // connector 1 change indicator
    uint8_t notify[16] = {};
    ucsi_put32(notify, QCOM_UCSI_OWNER);
    ucsi_put32(notify + 4, 2);
    ucsi_put32(notify + 8, kUcsiOpNotify);
    uint8_t tx[128] = {};
    uint32_t txLen = qcom_ucsi_receive(notify, sizeof(notify), tx);
    runPmicUcsiPostReceive(&s);
    pumpUcsi(ppm, s, tx, txLen);
}

int main() {
    // -------------------------------------------------------------------------
    // Scenario 1 (Bug 1): Stubborn PD charger hangs SET_UOR on kUcsiCciBusy ->
    // kUcsiFailed -> qcom_ucsi_recover() issues PPM_RESET directly -> recovers to
    // kUcsiReady -> suppresses repeat SET_UOR on same charger -> subsequent swap
    // to TCL R27U61 monitor cleanly enters kRoleHost!
    // -------------------------------------------------------------------------
    {
        FakePpm ppm;
        // Real live tablet status from stubborn cable: connected=1, opmode=3(PD), usb=1, partner=1(DFP), altmode=0
        constexpr uint32_t kChargerStatus = 0x202b5a46u;
        constexpr uint32_t kMonitorStatus = 0x406b0800u; // connected=1, opmode=3(PD), usb=1, altmode=1, partner=2(UFP)
        ppm.status = kChargerStatus;
        ppm.hangSetUor = true;
        Session s{};
        uint8_t tx[128] = {};

        uint32_t n = qcom_ucsi_start(tx);
        pumpUcsi(ppm, s, tx, n);
        assert(gUcsi.state == kUcsiReady);
        assert(gLastCableRole == kRoleDevice);
        assert(!qcom_ucsi_failed());

        // Trigger SET_UOR(DFP); PPM sticks in kUcsiCciBusy.
        n = qcom_ucsi_request_data_host(tx);
        assert(n > 0);
        pumpUcsi(ppm, s, tx, n);
        assert(gUcsi.state == kUcsiSetDataHost && gUcsi.polling != 0);

        // Drive 251 polls until kUcsiFailed (st=12).
        for (int i = 0; i <= kUcsiPollsPerCommand; ++i) {
            n = qcom_ucsi_tick(tx);
            if (n > 0) pumpUcsi(ppm, s, tx, n);
        }
        assert(qcom_ucsi_failed());
        assert(gUcsi.state == kUcsiFailed);
        assert(gUcsi.cci == kUcsiCciBusy);
        assert(!qcom_ucsi_can_pause());

        // Recover via qcom_ucsi_recover(): MUST send PPM_RESET directly (bypasses kUcsiFirstRead BUSY hang).
        n = qcom_ucsi_recover(tx);
        assert(n > 0);
        assert(ucsi_get32(tx + 8) == kUcsiOpWrite);
        assert((ucsi_get32(tx + 12 + kUcsiOffControl) & 0xffu) == 0x01u); // PPM_RESET
        pumpUcsi(ppm, s, tx, n);
        assert(ppm.resetCount == 2); // initial reset + recovery reset
        assert(!qcom_ucsi_failed());
        assert(gUcsi.state == kUcsiReady);
        assert(qcom_ucsi_can_pause());
        // Same stubborn charger is still attached (with no connect_change bit 14):
        // SET_UOR must now be suppressed so we never enter a reset loop!
        uint32_t staleNoCc = kChargerStatus & ~(1u << 14);
        assert(gUcsi.data_host_error == 1);
        assert(qcom_ucsi_data_host() == -95);
        assert(qcom_ucsi_request_data_host(tx) == 0u);
        (void)staleNoCc;

        // Now unplug charger -> connected=0 clears data_host_error and switches to kRoleNone.
        gVbus = false;
        sendNotify(ppm, s, 0x00004000u); // connect_change=1, connected=0
        assert(gUcsi.state == kUcsiReady);
        assert(gLastCableRole == kRoleNone);
        assert(gUcsi.data_host_error == 0);

        // Plug in TCL R27U61 monitor -> connected=1, partner=2(UFP), usb=1, altmode=1 -> kRoleHost!
        gVbus = true;
        sendNotify(ppm, s, kMonitorStatus | (1u << 14));
        assert(gUcsi.state == kUcsiReady);
        assert(gUcsi.partner == kUcsiPartnerUfp);
        assert(gLastCableRole == kRoleHost);
    }

    // -------------------------------------------------------------------------
    // Scenario 2 (Bug 2): Single-cable monitor plugged at boot.
    // DP AltMode arrives when partner=1/altmode=0, then UCSI updates same physical
    // connection to partner=2(UFP)/altmode=1 (status=0x406b0800, connect_change=0).
    // gBoardUcsiGen increments, but physGen stays unchanged -> DP MUST NOT be cleared!
    // Later real detach MUST still clear DP cleanly.
    // -------------------------------------------------------------------------
    {
        gDpNotifyCalls = gDpClearCalls = gDwcAltCalls = gOtgPortChanges = 0;
        gDpLastSvid = 0; gDpLastW2 = 0;
        gVbus = true;
        FakePpm ppm;
        constexpr uint32_t kInitialConn = (1u << 19) | (3u << 16) | (1u << 21) | (1u << 29); // PD DFP, alt=0
        constexpr uint32_t kMonitorUfpAlt = 0x406b0800u; // same cable: PD UFP, alt=1, connect_change=0
        ppm.status = kInitialConn;
        Session s{};
        uint8_t tx[128] = {};

        uint32_t n = qcom_ucsi_start(tx);
        pumpUcsi(ppm, s, tx, n);
        uint32_t boardGen1 = 0, physGen1 = 0, st1 = 0;
        assert(qcom_ucsi_connection(&boardGen1, &st1));
        assert(qcom_ucsi_phys_connection(&physGen1, &st1));

        // PMIC GLINK delivers DP AltMode (svid=0xff01, mux=2, hpd=1).
        queueAltmode(&s, 0xff01, 0, 0, 2, 0x20000u, 0xff010603u, 0x43u, 0u);
        assert(gDpNotifyCalls == 1 && gDpClearCalls == 0 && gDpLastSvid == 0xff01);
        assert(s.alt.valid && !s.alt.pending && s.alt.generation == physGen1);

        // Same physical cable transitions partner 1->2 and altmode 0->1 (no detach / no connect_change).
        sendNotify(ppm, s, kMonitorUfpAlt);
        uint32_t boardGen2 = 0, physGen2 = 0, st2 = 0;
        assert(qcom_ucsi_connection(&boardGen2, &st2));
        assert(qcom_ucsi_phys_connection(&physGen2, &st2));
        assert(boardGen2 != boardGen1); // board gen MUST still bump for charger/OTG consumers
        assert(physGen2 == physGen1);   // physical gen MUST remain unchanged
        assert(gDpClearCalls == 0);     // DP AltMode MUST NOT be wiped!
        assert(gDpLastSvid == 0xff01);
        assert(!s.alt.pending && !s.altmodeNeedEnable);
        assert(gLastCableRole == kRoleHost);

        // Real detach MUST still clear DP even without a PAN detach notification.
        gVbus = false;
        sendNotify(ppm, s, 0x00004000u); // connected=0, connect_change=1
        assert(gDpClearCalls == 1);
        assert(gDpLastSvid == 0);
        assert(s.altmodeNeedEnable);
    }

    // -------------------------------------------------------------------------
    // Scenario 3: Early-boot ordering where DP AltMode arrives BEFORE initial UCSI
    // status read completes, followed by roleBits transition, then real detach.
    // -------------------------------------------------------------------------
    {
        gDpNotifyCalls = gDpClearCalls = gDwcAltCalls = 0;
        gDpLastSvid = 0;
        gVbus = true;
        FakePpm ppm;
        constexpr uint32_t kInitialConn = (1u << 19) | (3u << 16) | (1u << 21) | (1u << 29);
        constexpr uint32_t kMonitorUfpAlt = 0x406b0800u;
        ppm.status = kInitialConn;
        Session s{};
        uint8_t tx[128] = {};

        uint32_t n = qcom_ucsi_start(tx);
        // AltMode arrives before UCSI completes initial read!
        queueAltmode(&s, 0xff01, 0, 0, 2, 0x20000u, 0xff010603u, 0x43u, 0u);
        assert(gDpNotifyCalls == 1 && gDpClearCalls == 0 && gDpLastSvid == 0xff01);
        assert(!s.alt.valid && !s.alt.pending);

        // Initial UCSI read finishes -> binds s.alt.valid without clearing DP.
        pumpUcsi(ppm, s, tx, n);
        assert(gDpClearCalls == 0 && gDpLastSvid == 0xff01);
        assert(s.alt.valid && !s.alt.pending);

        // Role bits change on same cable -> still preserves DP.
        sendNotify(ppm, s, kMonitorUfpAlt);
        assert(gDpClearCalls == 0 && gDpLastSvid == 0xff01);

        // Real detach -> bound early route is now cleanly invalidated.
        gVbus = false;
        sendNotify(ppm, s, 0x00004000u);
        assert(gDpClearCalls == 1 && gDpLastSvid == 0);
    }

    return 0;
}
"""
        )
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "ucsi_recovery_altmode"
            compiler = CXX
            extra_flags = []
            llvm_cxx = Path("/opt/homebrew/opt/llvm/bin/clang++")
            if os.uname().sysname == "Darwin":
                if "CXX" not in os.environ and llvm_cxx.exists():
                    sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
                    compiler = str(llvm_cxx)
                    extra_flags = ["-isysroot", sdk, "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
            else:
                extra_flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
            subprocess.run(
                [
                    compiler,
                    "-std=c++17",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    *_address_warn_flags(compiler),
                    *extra_flags,
                    "-x",
                    "c++",
                    "-",
                    "-o",
                    str(exe),
                ],
                input=harness,
                text=True,
                check=True,
            )
            subprocess.run([str(exe)], cwd=tmp, check=True, timeout=10)

    @unittest.skipUnless(shutil.which(CXX), "需要 C++17 编译器")
    def test_missing_phys_connection_symbol_requests_fresh_pan(self):
        pmic_deferred = extract_section(PMIC_SRC, "struct DeferredAltmode {", "struct Session {")
        pmic_alt = extract_section(
            PMIC_SRC,
            "static bool portReady()",
            "// The official oplus_ap_init_adsp_gague",
        )
        pmic_rx_ucsi = extract_section(
            PMIC_SRC,
            "            uint32_t gen = 0, status = 0;\n            if (qcom_ucsi_connection",
            "            if (s->pumpAttempt) {",
        )
        harness = (
            r"""
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstring>

static bool gSleeping = false;
static bool gPortReady = false;
static bool gLogicalValid = true;
static uint32_t gLogicalGen = 1u;
static uint32_t gLogicalStatus = (1u << 19) | (3u << 16) | (1u << 21) | (1u << 29);
static int gDpNotifyCalls = 0, gDpClearCalls = 0, gDwcAltCalls = 0, gOtgPortChanges = 0;
static uint16_t gDpLastSvid = 0;

static bool opd2404_system_sleep_in_progress() { return gSleeping; }
static bool opd2404_usb_port_ready() { return gPortReady; }
static bool qcom_ucsi_connection(uint32_t *g, uint32_t *st) {
    if (!gLogicalValid) return false;
    if (g) *g = gLogicalGen;
    if (st) *st = gLogicalStatus;
    return true;
}
// Simulate weak_import qcom_ucsi_phys_connection absent (nullptr).
static bool (*const qcom_ucsi_phys_connection)(uint32_t *, uint32_t *) = nullptr;

static void qcom_dwc3_altmode(uint16_t, uint8_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t, uint32_t) {
    ++gDwcAltCalls;
}
static void opd2404_dp_altmode_notify(uint16_t svid, uint8_t, uint8_t, uint8_t,
                                      uint32_t, uint32_t, uint32_t, uint32_t) {
    ++gDpNotifyCalls;
    gDpLastSvid = svid;
    if (svid == 0) ++gDpClearCalls;
}
static void qcom_dwc3_orientation(int, uint32_t) {}
static void qcom_dwc3_otg_hint(int) {}
"""
            + pmic_deferred
            + r"""
struct Session {
    DeferredAltmode alt;
    uint32_t altmodeRxCount;
    uint32_t altmodeAckPort;
    uint32_t altmodeNeedAck;
    bool altmodeNeedEnable;
    bool changed;
    uint32_t lastUcsiGen, lastUcsiStatus, lastUcsiPhysGen;
    struct { int otgRequested, otgConfirmed; } chg;
};
static bool otgSource(uint32_t status) {
    const unsigned partner = status >> 29;
    return (status & (3u << 19)) == (3u << 19) && (partner == 0 || partner == 2 || partner == 4);
}
static void otgPortChanged(Session *) { ++gOtgPortChanges; }
"""
            + pmic_alt
            + r"""
static void runPmicUcsiPostReceive(Session *s) {
"""
            + pmic_rx_ucsi
            + r"""
}

int main() {
    Session s{};
    // 0. Early AltMode PAN before first valid UCSI status read (lastUcsiGen==0, lastUcsiStatus==0):
    //    must NOT falsely clear DP on initial zero status when qcom_ucsi_phys_connection is absent.
    gPortReady = true;
    gLogicalValid = false;
    queueAltmode(&s, 0xff01, 0, 0, 2, 0x20000u, 0xff010603u, 0x43u, 0u);
    assert(gDpLastSvid == 0xff01 && gDpClearCalls == 0);
    runPmicUcsiPostReceive(&s);
    deliverAltmode(&s, true);
    assert(gDpLastSvid == 0xff01 && gDpClearCalls == 0 && !s.alt.pending);

    // 1. Deferred AltMode while port not ready & qcom_ucsi_phys_connection absent:
    //    ACK count still increments independently; when port becomes ready, deferred
    //    delivery requests a fresh PAN instead of trusting logical gLogicalGen.
    s = Session{};
    gDpNotifyCalls = gDpClearCalls = gDwcAltCalls = gOtgPortChanges = 0;
    gDpLastSvid = 0;
    gLogicalValid = true;
    gPortReady = false;
    queueAltmode(&s, 0xff01, 0, 0, 2, 0x20000u, 0xff010603u, 0x43u, 0u);
    assert(s.altmodeNeedAck == 1u && s.alt.pending && !s.alt.valid);
    gPortReady = true;
    deliverAltmode(&s, true);
    assert(s.altmodeNeedEnable && !s.alt.pending && gDpClearCalls == 1 && s.altmodeNeedAck == 1u);

    // 2. Immediate delivery while port ready succeeds; same-cable logical gen bump
    //    (PD role change, still connected) must NOT drop DP; real detach MUST clear DP.
    s.altmodeNeedEnable = false;
    gDpClearCalls = 0;
    queueAltmode(&s, 0xff01, 0, 0, 2, 0x20000u, 0xff010603u, 0x43u, 0u);
    assert(s.altmodeNeedAck == 2u && gDpLastSvid == 0xff01 && gDpClearCalls == 0);
    gLogicalGen = 2u;
    gLogicalStatus = 0x406b0800u; // still connected, PD role changed
    runPmicUcsiPostReceive(&s);
    deliverAltmode(&s, true);
    assert(gDpClearCalls == 0 && gDpLastSvid == 0xff01 && !s.altmodeNeedEnable);

    gLogicalGen = 3u;
    gLogicalStatus = 0x00004000u; // real detach
    runPmicUcsiPostReceive(&s);
    deliverAltmode(&s, true);
    assert(gDpClearCalls == 1 && gDpLastSvid == 0 && s.altmodeNeedEnable);
    return 0;
}
"""
        )
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "ucsi_missing_phys_sym"
            subprocess.run(
                [CXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", *_address_warn_flags(CXX),
                 "-x", "c++", "-", "-o", str(exe)],
                input=harness, text=True, check=True,
            )
            subprocess.run([str(exe)], cwd=tmp, check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
