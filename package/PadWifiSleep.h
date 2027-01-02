// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650 + WCN7850) PCIe0 s2idle power-down sequence and in-memory wake reconnect state.
// Shared between PadWifiPower.inc, WifiNet.cpp, and host-side unit tests.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// OPD2404 stock FDT GPIO and GCC/PARF/DBI offsets:
//   - GPIO 16 (0x0f110000): WLAN_EN
//   - GPIO 17 (0x0f111000): BT_EN  (MUST NOT be touched by Wi-Fi suspend so Bluetooth stays alive)
//   - GPIO 94 (0x0f15e000): PCIe0 PERST# (active low)
#define OPD2404_WIFI_GPIO_WLAN_EN         16u
#define OPD2404_WIFI_GPIO_BT_EN           17u
#define OPD2404_WIFI_GPIO_PERST           94u
#define OPD2404_WIFI_GPIO_IO_OFF          0x04u
#define OPD2404_WIFI_GPIO_OUT_HIGH        0x02u

#define OPD2404_WIFI_GCC_VOTE0_OFF        0x52000u
#define OPD2404_WIFI_GCC_VOTE0_MASK       ((1u << 12) | (1u << 19) | (1u << 22))
#define OPD2404_WIFI_GCC_VOTE8_OFF        0x52008u
#define OPD2404_WIFI_GCC_VOTE8_MASK       0x7fu
#define OPD2404_WIFI_GCC_GDSC_VOTE_OFF    0x5214cu
#define OPD2404_WIFI_GCC_GDSC_VOTE_MASK   ((1u << 0) | (1u << 3))
#define OPD2404_WIFI_GCC_PCIE0_GDSC_OFF   0x6b004u
#define OPD2404_WIFI_GCC_PCIE0_CFG_GDSC   0x6b008u
#define OPD2404_WIFI_GCC_CFG_AHB_CBCR     0x6b020u
#define OPD2404_WIFI_GCC_MSTR_AXI_CBCR    0x6b02cu
#define OPD2404_WIFI_GCC_SLV_AXI_CBCR     0x6b038u
#define OPD2404_WIFI_GCC_SLV_Q2A_CBCR     0x6b03cu
#define OPD2404_WIFI_GCC_PIPE_MUX_OFF     0x6b070u
#define OPD2404_WIFI_GCC_PHY_GDSC_OFF     0x6c000u
#define OPD2404_WIFI_GCC_PHY_CFG_GDSC     0x6c004u
#define OPD2404_WIFI_PIPE_MUX_XO          2u

#define OPD2404_WIFI_PARF_PHY_CTRL_OFF    0x40u
#define OPD2404_WIFI_PARF_LTSSM_OFF       0x1b0u
#define OPD2404_WIFI_PARF_LTSSM_EN        (1u << 8)

#define OPD2404_WIFI_DBI_CMD_OFF          0x04u
#define OPD2404_WIFI_DBI_PORT_DEBUG0_OFF  0x728u
#define OPD2404_WIFI_DBI_MSI_EN_OFF       0x828u
#define OPD2404_WIFI_DBI_MSI_MASK_OFF     0x82cu

#define OPD2404_WIFI_TCSR_CLKREF_OFF      0x100u

enum opd2404_wifi_mmio_space {
    kOpdWifiMmioCfg = 0,     // 0x60100000 (Endpoint config space)
    kOpdWifiMmioDbi = 1,     // 0x60000000 (Root port DBI)
    kOpdWifiMmioParf = 2,    // 0x01c00000 (PCIe0 PARF)
    kOpdWifiMmioGcc = 3,     // 0x00100000 (SM8650 GCC)
    kOpdWifiMmioRef = 4,     // 0x01ff1000 (TCSR PCIe clkref)
    kOpdWifiMmioWlanEn = 5,  // 0x0f110000 (TLMM GPIO 16 WLAN_EN)
    kOpdWifiMmioPerst = 6,   // 0x0f15e000 (TLMM GPIO 94 PERST#)
};

struct opd2404_wifi_pci_hw_ops {
    uint32_t (*read32)(void *ctx, int space, uint32_t offset);
    void (*write32)(void *ctx, int space, uint32_t offset, uint32_t value);
    void (*sleep_ms)(void *ctx, uint32_t ms);
};

static inline bool opd2404_wifi_hw_bits(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx,
    int space, uint32_t offset, uint32_t mask, uint32_t value)
{
    const uint32_t old = ops->read32(ctx, space, offset);
    if (old == 0xffffffffu) return false;
    ops->write32(ctx, space, offset, (old & ~mask) | (value & mask));
    return true;
}

static inline bool opd2404_wifi_pcie_mmio_ready(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx)
{
    if (!ops || !ops->read32) return false;
    const uint32_t core_gdsc = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PCIE0_GDSC_OFF);
    if (core_gdsc == 0xffffffffu || (core_gdsc & (1u << 31)) == 0u) return false;
    const uint32_t vote0 = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_VOTE0_OFF);
    if (vote0 == 0xffffffffu || (vote0 & OPD2404_WIFI_GCC_VOTE0_MASK) != OPD2404_WIFI_GCC_VOTE0_MASK)
        return false;
    const uint32_t vote8 = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_VOTE8_OFF);
    if (vote8 == 0xffffffffu || (vote8 & OPD2404_WIFI_GCC_VOTE8_MASK) != OPD2404_WIFI_GCC_VOTE8_MASK)
        return false;
    const uint32_t branches[4] = {
        OPD2404_WIFI_GCC_CFG_AHB_CBCR,
        OPD2404_WIFI_GCC_MSTR_AXI_CBCR,
        OPD2404_WIFI_GCC_SLV_AXI_CBCR,
        OPD2404_WIFI_GCC_SLV_Q2A_CBCR,
    };
    for (unsigned i = 0; i < 4u; ++i) {
        const uint32_t v = ops->read32(ctx, kOpdWifiMmioGcc, branches[i]);
        if (v == 0xffffffffu || (v & (1u << 31)) != 0u) return false;
    }
    return true;
}

// Ordered PCIe0 + WCN7850 WLAN power-down for s2idle:
//   1. Disable Endpoint & Root Port bus mastering/MMIO and mask DBI iMSI ONLY when
//      Core GDSC and all PCIe0 GCC branch clocks are confirmed active (prevents NoC fault)
//   2. Stop PARF LTSSM and verify exit from L0 (0x11)
//   3. Assert PERST# (GPIO 94 low), wait >= 2 ms, then deassert WLAN_EN (GPIO 16 low);
//      BT_EN (GPIO 17) and shared RPMh WCN rails remain untouched for Bluetooth coexistence
//   4. Power down PARF PHY (only while clocked) and switch GCC pipe_clk mux to XO (2)
//   5. Drop PCIe0 clock votes in GCC 0x52008 (0x7f) and 0x52000 (bits 12,19,22) only
//   6. Disable TCSR clkref (0x100 bit 0) and withdraw APCS GDSC collapse votes in
//      GCC 0x5214c (bits 0 and 3, per SM8650 gcc-sm8650.c VOTABLE | POLL_CFG_GDSCR)
//      plus direct GDSCR SW_COLLAPSE, then confirm power-down completion.
static inline bool opd2404_wifi_pci_suspend_sequence(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx, bool endpoint_reachable)
{
    if (!ops || !ops->read32 || !ops->write32 || !ops->sleep_ms) return false;

    bool all_ok = true;
    const uint32_t core_gdsc = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PCIE0_GDSC_OFF);
    if (core_gdsc == 0xffffffffu) all_ok = false;
    const bool mmio_ready = opd2404_wifi_pcie_mmio_ready(ops, ctx);

    if (mmio_ready) {
        const uint32_t live_dbg = ops->read32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_PORT_DEBUG0_OFF);
        const bool link_in_l0 = (live_dbg != 0xffffffffu) && ((live_dbg & 0x3fu) == 0x11u);
        if (endpoint_reachable && link_in_l0) {
            const uint32_t ep_id = ops->read32(ctx, kOpdWifiMmioCfg, 0u);
            if (ep_id == 0xffffffffu) {
                all_ok = false;
            } else if (ep_id == 0x110717cbu) {
                if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioCfg, OPD2404_WIFI_DBI_CMD_OFF, 7u, 0u)) {
                    all_ok = false;
                }
            }
        } else if (endpoint_reachable) {
            all_ok = false;
        }
        ops->write32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_MSI_EN_OFF, 0u);
        ops->write32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_MSI_MASK_OFF, 0xffffffffu);
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_CMD_OFF, 7u, 0u)) {
            all_ok = false;
        }
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioParf, OPD2404_WIFI_PARF_LTSSM_OFF,
                                  OPD2404_WIFI_PARF_LTSSM_EN, 0u)) {
            all_ok = false;
        }
        bool ltssm_stopped = false;
        for (unsigned i = 0; i < 20u; ++i) {
            const uint32_t dbg = ops->read32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_PORT_DEBUG0_OFF);
            if (dbg != 0xffffffffu && (dbg & 0x3fu) != 0x11u) {
                ltssm_stopped = true;
                break;
            }
            ops->sleep_ms(ctx, 1u);
        }
        if (!ltssm_stopped) all_ok = false;
    }

    // Always pull PERST# low before WLAN_EN low; never touch BT_EN (GPIO 17).
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioPerst, OPD2404_WIFI_GPIO_IO_OFF,
                              OPD2404_WIFI_GPIO_OUT_HIGH, 0u)) {
        all_ok = false;
    }
    ops->sleep_ms(ctx, 2u);
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioWlanEn, OPD2404_WIFI_GPIO_IO_OFF,
                              OPD2404_WIFI_GPIO_OUT_HIGH, 0u)) {
        all_ok = false;
    }

    const uint32_t perst_io = ops->read32(ctx, kOpdWifiMmioPerst, OPD2404_WIFI_GPIO_IO_OFF);
    const uint32_t wlan_io = ops->read32(ctx, kOpdWifiMmioWlanEn, OPD2404_WIFI_GPIO_IO_OFF);
    if (perst_io == 0xffffffffu || (perst_io & OPD2404_WIFI_GPIO_OUT_HIGH) != 0u ||
        wlan_io == 0xffffffffu || (wlan_io & OPD2404_WIFI_GPIO_OUT_HIGH) != 0u) {
        all_ok = false;
    }

    if (mmio_ready) {
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioParf, OPD2404_WIFI_PARF_PHY_CTRL_OFF, 1u, 1u)) {
            all_ok = false;
        }
    }

    // Switch pipe_clk mux back to XO before gating clocks and collapsing GDSCs.
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PIPE_MUX_OFF,
                              3u, OPD2404_WIFI_PIPE_MUX_XO)) {
        all_ok = false;
    }
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_VOTE8_OFF,
                              OPD2404_WIFI_GCC_VOTE8_MASK, 0u)) {
        all_ok = false;
    }
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_VOTE0_OFF,
                              OPD2404_WIFI_GCC_VOTE0_MASK, 0u)) {
        all_ok = false;
    }
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioRef, OPD2404_WIFI_TCSR_CLKREF_OFF, 1u, 0u)) {
        all_ok = false;
    }

    // Withdraw SM8650 VOTABLE GDSC votes in 0x5214c (BIT(0)=pcie_0_gdsc, BIT(3)=pcie_0_phy_gdsc)
    // and assert direct SW_COLLAPSE in both GDSCRs.
    const bool voteCollapsed = opd2404_wifi_hw_bits(
        ops, ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_GDSC_VOTE_OFF,
        OPD2404_WIFI_GCC_GDSC_VOTE_MASK, OPD2404_WIFI_GCC_GDSC_VOTE_MASK);
    const bool phyCollapsed = opd2404_wifi_hw_bits(
        ops, ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PHY_GDSC_OFF, 1u, 1u);
    const bool coreCollapsed = opd2404_wifi_hw_bits(
        ops, ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PCIE0_GDSC_OFF, 1u, 1u);
    if (!voteCollapsed || !phyCollapsed || !coreCollapsed) all_ok = false;
    // Wait for both SM8650 POLL_CFG_GDSCR domains to confirm collapse via valid
    // CFG_GDSCR GDSC_POWER_DOWN_COMPLETE (bit 15) and non-faulting GDSCR readback.
    for (unsigned poll = 0; poll < 50u; ++poll) {
        const uint32_t vote_after = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_GDSC_VOTE_OFF);
        const uint32_t phy_after = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PHY_GDSC_OFF);
        const uint32_t core_after = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PCIE0_GDSC_OFF);
        const uint32_t phy_cfg = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PHY_CFG_GDSC);
        const uint32_t core_cfg = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PCIE0_CFG_GDSC);
        const bool vote_ok = (vote_after != 0xffffffffu) &&
            ((vote_after & OPD2404_WIFI_GCC_GDSC_VOTE_MASK) == OPD2404_WIFI_GCC_GDSC_VOTE_MASK);
        const bool phy_off = (phy_after != 0xffffffffu) && (phy_cfg != 0xffffffffu) &&
            ((phy_cfg & (1u << 15)) != 0u);
        const bool core_off = (core_after != 0xffffffffu) && (core_cfg != 0xffffffffu) &&
            ((core_cfg & (1u << 15)) != 0u);
        if (vote_ok && phy_off && core_off)
            return all_ok;
        ops->sleep_ms(ctx, 1u);
    }
    return false;
}

// Ephemeral in-memory session snapshot:
//   - `pending`: candidate credentials of an in-flight join request (never treated as verified)
//   - `verified`: last session that actually completed authorization into NW_STA_UP
// Wiped immediately on explicit user disconnect or radio power-off.
struct opd2404_wifi_saved_session {
    bool valid;
    bool has_bssid;
    uint8_t ssid_len;
    uint8_t pass_len;
    uint32_t auth_upper;
    uint8_t ssid[32];
    uint8_t bssid[6];
    char pass[65];
};

static inline void opd2404_wifi_session_wipe(struct opd2404_wifi_saved_session *s)
{
    if (!s) return;
    volatile uint8_t *p = (volatile uint8_t *)s;
    for (size_t i = 0; i < sizeof(*s); ++i) p[i] = 0u;
}

static inline void opd2404_wifi_session_save(
    struct opd2404_wifi_saved_session *s,
    const uint8_t *ssid, uint32_t ssid_len,
    const uint8_t *bssid, bool has_bssid,
    const char *pass, uint32_t pass_len,
    uint32_t auth_upper)
{
    if (!s) return;
    opd2404_wifi_session_wipe(s);
    if (!ssid || ssid_len == 0u || ssid_len > 32u || pass_len > 64u) return;
    memcpy(s->ssid, ssid, ssid_len);
    s->ssid_len = (uint8_t)ssid_len;
    if (has_bssid && bssid) {
        memcpy(s->bssid, bssid, 6u);
        s->has_bssid = true;
    }
    if (pass && pass_len > 0u) {
        memcpy(s->pass, pass, pass_len);
        s->pass_len = (uint8_t)pass_len;
    }
    s->auth_upper = auth_upper;
    s->valid = true;
}

// Promote a pending join candidate into the verified post-wake fallback session
// ONLY after 802.11 port authorization succeeds (NW_RES_OK && state == NW_STA_UP).
static inline void opd2404_wifi_session_commit(
    struct opd2404_wifi_saved_session *verified,
    struct opd2404_wifi_saved_session *pending,
    const uint8_t *active_bssid, bool has_active_bssid)
{
    if (!verified || !pending || !pending->valid) return;
    opd2404_wifi_session_save(
        verified,
        pending->ssid, pending->ssid_len,
        has_active_bssid && active_bssid ? active_bssid : pending->bssid,
        (has_active_bssid && active_bssid != NULL) || pending->has_bssid,
        pending->pass_len ? pending->pass : NULL, pending->pass_len,
        pending->auth_upper);
    opd2404_wifi_session_wipe(pending);
}

// A failure only invalidates the exact credential which was tried.
static inline bool opd2404_wifi_same_profile(const struct opd2404_wifi_saved_session *s,
    const uint8_t *ssid, uint32_t ssid_len, uint32_t auth, const char *pass, uint32_t length)
{
    return s && s->valid && ssid && s->ssid_len == ssid_len &&
           s->auth_upper == auth && s->pass_len == length &&
           !memcmp(s->ssid, ssid, ssid_len) && (!length || (pass && !memcmp(s->pass, pass, length)));
}
static inline void opd2404_wifi_session_on_connect_fail(
    struct opd2404_wifi_saved_session *verified,
    struct opd2404_wifi_saved_session *pending,
    bool is_bad_key)
{
    if (is_bad_key && pending && pending->valid && opd2404_wifi_same_profile(
            verified, pending->ssid, pending->ssid_len, pending->auth_upper,
            pending->pass, pending->pass_len)) {
        opd2404_wifi_session_wipe(verified);
    }
    if (pending) {
        opd2404_wifi_session_wipe(pending);
    }
}

enum opd2404_wifi_wake_step {
    kOpdWifiWakeDone = 0,        // Legacy driver
    kOpdWifiWakeCancelled = 4,
    kOpdWifiWakeExhausted = 5,
    kOpdWifiWakeLinked = 6,
    kOpdWifiWakeBusy = 1,        // Scan or authentication in progress: wait without consuming scan budget
    kOpdWifiWakeNeedScan = 2,    // Supplementary scan queued by the network worker
    kOpdWifiWakeStartedJoin = 3, // Target SSID found and connect queued: continue monitoring until NW_STA_UP
};
