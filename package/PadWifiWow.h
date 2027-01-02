// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650 + WCN7850) Plan 2 (WoW / Keep-Link) Probe 1 telemetry,
// PCIe capability/L1SS/D3hot state machine, M1-M4 policy gate, and macOS 27.3
// Apple80211 WoW/Offload wire helpers.
// Shared between PadWifiPower.inc, PadWifiRuntime.cpp, nw_wifi.c, and host unit tests.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Probe 1 firmware WMI + MHI snapshot filled by ath12k (nw_wifi.c).
// Kept above the OPD2404_WIFI_WOW_BRIDGE_ONLY guard so freestanding Linux
// shim translation units (nw_wifi.c) can include this ABI cleanly without
// pulling libc <stdio.h>/<string.h> or PadWifiSleep.h.
#define OPD2404_WIFI_WOW_SVC_WORDS 8u
#define OPD2404_WOW_F_ENABLE_WMI   (1u << 0)
#define OPD2404_WOW_F_QUIESCE_HIF  (1u << 1)
#define OPD2404_WOW_F_ARM_MAGIC    (1u << 2)
#define OPD2404_WOW_F_ARP_OFFLOAD  (1u << 3)
#define OPD2404_WOW_F_KEEPALIVE    (1u << 4)
#define OPD2404_WOW_F_ARM_PATTERN  (1u << 5)

struct opd2404_wifi_wow_fw_caps {
    bool valid;
    bool wmi_wow_supported;
    bool hw_supports_suspend;
    bool wow_compiled;
    uint32_t mhi_state;
    uint32_t mhi_ee;
    uint32_t svc_words_count;
    uint64_t svc_map[OPD2404_WIFI_WOW_SVC_WORDS];
};

#ifndef OPD2404_WIFI_WOW_BRIDGE_ONLY

#if !defined(KERNEL) && !defined(XNU_KERNEL_PRIVATE)
#include <stdio.h>
#endif
#include <string.h>
#include "PadWifiSleep.h"

// SM8650 PARF / PCIe standard & extended capability offsets for Probe 1 & Plan 2a.
// GCC offsets and clock-gate checks come directly from PadWifiSleep.h.

#define OPD2404_WIFI_WOW_PARF_SYS_CTRL_OFF   0x0000u
#define OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF    0x0020u
#define OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1   (1u << 5)
#define OPD2404_WIFI_WOW_PARF_PHY_CTRL_OFF   0x0040u
#define OPD2404_WIFI_WOW_PARF_LTSSM_OFF      0x01b0u
#define OPD2404_WIFI_WOW_PARF_DEV_TYPE_OFF   0x1000u

// TLMM offsets relative to kOpdWifiMmioPerst (0x0f15e000, mapped 0x3000 bytes):
//   +0x0000 = GPIO 94 (PERST#), +0x1000 = GPIO 95 (CLKREQ_N), +0x2000 = GPIO 96 (WAKE#)
#define OPD2404_WIFI_WOW_GPIO94_CFG_OFF      0x0000u
#define OPD2404_WIFI_WOW_GPIO94_IO_OFF       0x0004u
#define OPD2404_WIFI_WOW_GPIO95_CFG_OFF      0x1000u
#define OPD2404_WIFI_WOW_GPIO95_IO_OFF       0x1004u
#define OPD2404_WIFI_WOW_GPIO96_CFG_OFF      0x2000u
#define OPD2404_WIFI_WOW_GPIO96_IO_OFF       0x2004u

// PCIe standard capability IDs and register offsets
#define OPD2404_PCI_CAP_PTR_OFF              0x34u
#define OPD2404_PCI_CAP_ID_PM                0x01u
#define OPD2404_PCI_CAP_ID_MSI               0x05u
#define OPD2404_PCI_CAP_ID_EXP               0x10u

#define OPD2404_PCI_PM_CTRL_OFF              0x04u
#define OPD2404_PCI_PM_CTRL_STATE_MASK       0x0003u
#define OPD2404_PCI_PM_CTRL_D0               0x0000u
#define OPD2404_PCI_PM_CTRL_D3HOT            0x0003u
#define OPD2404_PCI_PM_CTRL_PME_ENABLE       0x0100u
#define OPD2404_PCI_PM_CTRL_PME_STATUS       0x8000u
#define OPD2404_PCI_PM_CAP_PME_D3HOT         (1u << 30)

#define OPD2404_PCI_EXP_DEVCAP_OFF           0x04u
#define OPD2404_PCI_EXP_DEVCTL_OFF           0x08u
#define OPD2404_PCI_EXP_LNKCAP_OFF           0x0cu
#define OPD2404_PCI_EXP_LNKCAP_ASPMS_SHIFT   10u
#define OPD2404_PCI_EXP_LNKCAP_ASPMS_L1      (1u << 11)
#define OPD2404_PCI_EXP_LNKCAP_CLKPM         (1u << 18)
#define OPD2404_PCI_EXP_LNKCTL_OFF           0x10u
#define OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK    0x0003u
#define OPD2404_PCI_EXP_LNKCTL_ASPM_L1       0x0002u
#define OPD2404_PCI_EXP_LNKCTL_CLKREQ_EN     0x0100u
#define OPD2404_PCI_EXP_DEVCAP2_OFF          0x24u
#define OPD2404_PCI_EXP_DEVCTL2_OFF          0x28u

// PCIe extended capability IDs (0x100..0xFFC)
#define OPD2404_PCI_EXT_CAP_START            0x100u
#define OPD2404_PCI_EXT_CAP_ID_AER           0x0001u
#define OPD2404_PCI_EXT_CAP_ID_LTR           0x0018u
#define OPD2404_PCI_EXT_CAP_ID_L1SS          0x001eu
#define OPD2404_PCI_L1SS_CAP_OFF             0x04u
#define OPD2404_PCI_L1SS_CTL1_OFF            0x08u
#define OPD2404_PCI_L1SS_CTL2_OFF            0x0cu

// Runtime Wi-Fi sleep policy mode (boot-arg: opd2404-wifi-wow, sysctl: hw.opd2404_wifi_wow).
// Default is 0 (legacy Plan 1 full PCIe power-down) for zero regression until opted in.
enum opd2404_wifi_wow_mode {
    kOpdWifiWowModePowerDown = 0,       // Legacy Plan 1: full stop + PCIe0 power-down
    kOpdWifiWowModeKeepLink = 1,        // Plan 2b-1: WMI WoW + KeepAlive + ARP + MHI M3 + SPI 141 wake (PCIe D0)
    kOpdWifiWowModeKeepLinkD3Hot = 2,   // Plan 2b-1 + D3hot: Mode 1 + EP D3hot (PME_En)
    kOpdWifiWowModeMax = 2,
};

struct opd2404_wifi_wow_mode_cfg {
    uint32_t wmi_flags;
    bool enter_d3hot;
    bool enable_aspm_l1;
    bool arm_spi_wake;
};

static inline struct opd2404_wifi_wow_mode_cfg opd2404_wifi_wow_mode_config(int mode)
{
    struct opd2404_wifi_wow_mode_cfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    const uint32_t full_wow = OPD2404_WOW_F_ENABLE_WMI |
                              OPD2404_WOW_F_QUIESCE_HIF |
                              OPD2404_WOW_F_ARM_MAGIC |
                              OPD2404_WOW_F_ARP_OFFLOAD |
                              OPD2404_WOW_F_KEEPALIVE |
                              OPD2404_WOW_F_ARM_PATTERN;
    switch (mode) {
    case kOpdWifiWowModeKeepLink:
        cfg.wmi_flags = full_wow;
        cfg.arm_spi_wake = true;
        break;
    case kOpdWifiWowModeKeepLinkD3Hot:
        cfg.wmi_flags = full_wow;
        cfg.enter_d3hot = true;
        cfg.arm_spi_wake = true;
        break;
    default:
        break;
    }
    return cfg;
}

enum opd2404_wifi_sleep_action {
    kOpdWifiSleepActionPowerDown = 0,
    kOpdWifiSleepActionKeepLink = 1,
};

enum opd2404_wifi_wow_gate_reason {
    kOpdWifiWowReasonOk = 0,
    kOpdWifiWowReasonModeOff = 1,
    kOpdWifiWowReasonNotPublished = 2,
    kOpdWifiWowReasonNotLinked = 3,
    kOpdWifiWowReasonFwRestarting = 4,
    kOpdWifiWowReasonAwdlActive = 5,
    kOpdWifiWowReasonCxCollapse = 6,
    kOpdWifiWowReasonLinkNotL0 = 7,
    kOpdWifiWowReasonNoMhiHooks = 8,
    kOpdWifiWowReasonMsiNotReady = 9,
    kOpdWifiWowReasonGpio96Low = 10,
};

struct opd2404_wifi_wow_gate_input {
    int mode;
    bool published;
    bool linked;
    bool fw_restarting;
    bool awdl_active;
    bool cx_stays_on;       // True for M1-M3 (WFI/C4/D4), false for M4 (CXPC)
    bool pcie_l0_healthy;
    bool mhi_hooks_ready;
    bool msi_ready;         // DBI mapped, SPI 141 attached, not storm-muted, PCIe MMIO active
    bool gpio96_high;       // WAKE# GPIO 96 resting high before arming Keep-Link
};

static inline int opd2404_wifi_choose_sleep_action(
    const struct opd2404_wifi_wow_gate_input *in,
    int *out_reason)
{
    int reason = kOpdWifiWowReasonOk;
    if (!in || in->mode <= kOpdWifiWowModePowerDown || in->mode > kOpdWifiWowModeMax) {
        reason = kOpdWifiWowReasonModeOff;
    } else if (!in->published) {
        reason = kOpdWifiWowReasonNotPublished;
    } else if (!in->linked) {
        reason = kOpdWifiWowReasonNotLinked;
    } else if (in->fw_restarting) {
        reason = kOpdWifiWowReasonFwRestarting;
    } else if (in->awdl_active) {
        reason = kOpdWifiWowReasonAwdlActive;
    } else if (!in->cx_stays_on) {
        reason = kOpdWifiWowReasonCxCollapse;
    } else if (!in->pcie_l0_healthy) {
        reason = kOpdWifiWowReasonLinkNotL0;
    } else if (!in->mhi_hooks_ready) {
        reason = kOpdWifiWowReasonNoMhiHooks;
    } else if (!in->msi_ready) {
        reason = kOpdWifiWowReasonMsiNotReady;
    } else if (!in->gpio96_high) {
        reason = kOpdWifiWowReasonGpio96Low;
    }
    if (out_reason) *out_reason = reason;
    return reason == kOpdWifiWowReasonOk
        ? kOpdWifiSleepActionKeepLink
        : kOpdWifiSleepActionPowerDown;
}

// Per-function PCIe standard + extended capability snapshot (Endpoint or Root Port).
struct opd2404_wifi_pcie_fn_caps {
    uint32_t vid_did;
    uint16_t cmd;
    uint16_t pm_cap_off;
    uint16_t msi_cap_off;
    uint16_t pcie_cap_off;
    uint16_t aer_ext_off;
    uint16_t ltr_ext_off;
    uint16_t l1ss_ext_off;
    uint32_t pm_cap;
    uint32_t pm_csr;
    uint32_t lnk_cap;
    uint32_t lnk_ctl_sta;
    uint32_t dev_cap2;
    uint32_t dev_ctl2;
    uint32_t l1ss_cap;
    uint32_t l1ss_ctl1;
    uint32_t l1ss_ctl2;
};

// Probe 1 hardware snapshot: PCIe0 EP + RP capabilities, PARF PM state, TLMM GPIO 94/95/96.
struct opd2404_wifi_wow_pcie_probe {
    bool valid;
    bool mmio_ready;
    uint32_t core_gdsc;
    uint32_t phy_gdsc;
    uint32_t ltssm_dbg;
    uint32_t parf_sys_ctrl;
    uint32_t parf_pm_ctrl;
    uint32_t parf_ltssm;
    uint32_t gpio94_cfg, gpio94_io;
    uint32_t gpio95_cfg, gpio95_io;
    uint32_t gpio96_cfg, gpio96_io;
    struct opd2404_wifi_pcie_fn_caps ep;
    struct opd2404_wifi_pcie_fn_caps rp;
};

// Saved PCIe register state across Plan 2a Keep-Link sleep/wake.
struct opd2404_wifi_keeplink_pci_state {
    bool valid;
    bool entered_d3hot;
    bool enabled_aspm_l1;
    bool d3hot_written;
    bool aspm_l1_written;
    uint16_t ep_pm_off;
    uint16_t ep_pcie_off;
    uint16_t rp_pcie_off;
    uint32_t ep_cmd;
    uint32_t ep_pmcsr;
    uint32_t ep_lnkctl;
    uint32_t rp_lnkctl;
    uint32_t parf_pm_ctrl;
};

// Runtime Keep-Link telemetry counters.
struct opd2404_wifi_wow_stats {
    int mode;
    int last_gate_reason;
    int last_m3_rc;
    int last_m0_rc;
    uint32_t kl_attempts;
    uint32_t kl_ok;
    uint32_t kl_fallbacks;
    uint32_t kl_m3_errors;
    uint32_t kl_pci_errors;
    uint32_t kl_resume_errors;
    uint32_t kl_last_suspend_ms;
    uint32_t kl_last_resume_ms;
    uint32_t kl_wow_wakes;
    uint8_t ipv4[4];
};

static inline void opd2404_wifi_wow_scan_fn_caps(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx,
    int space, struct opd2404_wifi_pcie_fn_caps *out)
{
    memset(out, 0, sizeof(*out));
    if (!ops || !ops->read32) return;
    const uint32_t vid_did = ops->read32(ctx, space, 0x00u);
    out->vid_did = vid_did;
    if (vid_did == 0u || vid_did == 0xffffffffu) return;
    out->cmd = (uint16_t)(ops->read32(ctx, space, OPD2404_WIFI_DBI_CMD_OFF) & 0xffffu);

    // Walk standard PCI capability list (0x34 -> 0x40..0xFC).
    const uint32_t cap_reg = ops->read32(ctx, space, OPD2404_PCI_CAP_PTR_OFF);
    if (cap_reg != 0xffffffffu) {
        uint8_t ptr = (uint8_t)(cap_reg & 0xfcu);
        uint64_t visited = 0u;
        for (unsigned guard = 0; ptr >= 0x40u && guard < 48u; ++guard) {
            const unsigned slot = (ptr - 0x40u) >> 2;
            if (slot < 64u) {
                if ((visited & (1ull << slot)) != 0u) break;
                visited |= (1ull << slot);
            }
            const uint32_t hdr = ops->read32(ctx, space, ptr);
            if (hdr == 0u || hdr == 0xffffffffu) break;
            const uint8_t id = (uint8_t)(hdr & 0xffu);
            const uint8_t next = (uint8_t)((hdr >> 8) & 0xfcu);
            if (id == OPD2404_PCI_CAP_ID_PM && !out->pm_cap_off) {
                out->pm_cap_off = ptr;
                out->pm_cap = hdr;
                out->pm_csr = ops->read32(ctx, space, ptr + OPD2404_PCI_PM_CTRL_OFF);
            } else if (id == OPD2404_PCI_CAP_ID_MSI && !out->msi_cap_off) {
                out->msi_cap_off = ptr;
            } else if (id == OPD2404_PCI_CAP_ID_EXP && !out->pcie_cap_off) {
                out->pcie_cap_off = ptr;
                out->lnk_cap = ops->read32(ctx, space, ptr + OPD2404_PCI_EXP_LNKCAP_OFF);
                out->lnk_ctl_sta = ops->read32(ctx, space, ptr + OPD2404_PCI_EXP_LNKCTL_OFF);
                out->dev_cap2 = ops->read32(ctx, space, ptr + OPD2404_PCI_EXP_DEVCAP2_OFF);
                out->dev_ctl2 = ops->read32(ctx, space, ptr + OPD2404_PCI_EXP_DEVCTL2_OFF);
            }
            if (next == ptr) break;
            ptr = next;
        }
    }

    // Walk PCIe Extended Capability list (0x100..0xFFC).
    uint32_t ext_off = OPD2404_PCI_EXT_CAP_START;
    uint16_t seen_ext[48];
    unsigned seen_cnt = 0u;
    for (unsigned guard = 0; ext_off >= 0x100u && ext_off <= 0xffcu && guard < 48u; ++guard) {
        if ((ext_off & 3u) != 0u) break;
        bool loop = false;
        for (unsigned i = 0; i < seen_cnt; ++i) {
            if (seen_ext[i] == (uint16_t)ext_off) { loop = true; break; }
        }
        if (loop) break;
        seen_ext[seen_cnt++] = (uint16_t)ext_off;

        const uint32_t hdr = ops->read32(ctx, space, ext_off);
        if (hdr == 0u || hdr == 0xffffffffu) break;
        const uint16_t ext_id = (uint16_t)(hdr & 0xffffu);
        const uint32_t next = (hdr >> 20) & 0xffcu;
        if (ext_id == OPD2404_PCI_EXT_CAP_ID_AER && !out->aer_ext_off) {
            out->aer_ext_off = (uint16_t)ext_off;
        } else if (ext_id == OPD2404_PCI_EXT_CAP_ID_LTR && !out->ltr_ext_off) {
            out->ltr_ext_off = (uint16_t)ext_off;
        } else if (ext_id == OPD2404_PCI_EXT_CAP_ID_L1SS && !out->l1ss_ext_off) {
            out->l1ss_ext_off = (uint16_t)ext_off;
            out->l1ss_cap = ops->read32(ctx, space, ext_off + OPD2404_PCI_L1SS_CAP_OFF);
            out->l1ss_ctl1 = ops->read32(ctx, space, ext_off + OPD2404_PCI_L1SS_CTL1_OFF);
            out->l1ss_ctl2 = ops->read32(ctx, space, ext_off + OPD2404_PCI_L1SS_CTL2_OFF);
        }
        if (next == 0u || next == ext_off) break;
        ext_off = next;
    }
}

// Probe 1 read-only hardware capture: safely inspects TLMM GPIO 94/95/96, GCC GDSCs,
// and (only when PCIe0 clocks & GDSC are verified active) PARF + RP DBI + EP config caps.
static inline bool opd2404_wifi_wow_probe_pcie_seq(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx,
    struct opd2404_wifi_wow_pcie_probe *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!ops || !ops->read32) return false;

    out->core_gdsc = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PCIE0_GDSC_OFF);
    out->phy_gdsc = ops->read32(ctx, kOpdWifiMmioGcc, OPD2404_WIFI_GCC_PHY_GDSC_OFF);
    out->gpio94_cfg = ops->read32(ctx, kOpdWifiMmioPerst, OPD2404_WIFI_WOW_GPIO94_CFG_OFF);
    out->gpio94_io  = ops->read32(ctx, kOpdWifiMmioPerst, OPD2404_WIFI_WOW_GPIO94_IO_OFF);
    out->gpio95_cfg = ops->read32(ctx, kOpdWifiMmioPerst, OPD2404_WIFI_WOW_GPIO95_CFG_OFF);
    out->gpio95_io  = ops->read32(ctx, kOpdWifiMmioPerst, OPD2404_WIFI_WOW_GPIO95_IO_OFF);
    out->gpio96_cfg = ops->read32(ctx, kOpdWifiMmioPerst, OPD2404_WIFI_WOW_GPIO96_CFG_OFF);
    out->gpio96_io  = ops->read32(ctx, kOpdWifiMmioPerst, OPD2404_WIFI_WOW_GPIO96_IO_OFF);

    out->mmio_ready = opd2404_wifi_pcie_mmio_ready(ops, ctx);
    if (!out->mmio_ready) {
        out->valid = true;
        return false;
    }

    out->parf_sys_ctrl = ops->read32(ctx, kOpdWifiMmioParf, OPD2404_WIFI_WOW_PARF_SYS_CTRL_OFF);
    out->parf_pm_ctrl  = ops->read32(ctx, kOpdWifiMmioParf, OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF);
    out->parf_ltssm    = ops->read32(ctx, kOpdWifiMmioParf, OPD2404_WIFI_WOW_PARF_LTSSM_OFF);
    out->ltssm_dbg     = ops->read32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_PORT_DEBUG0_OFF);

    opd2404_wifi_wow_scan_fn_caps(ops, ctx, kOpdWifiMmioDbi, &out->rp);
    const uint32_t ltssm_state = out->ltssm_dbg & 0x3fu;
    if (out->ltssm_dbg != 0xffffffffu && (ltssm_state == 0x11u || ltssm_state == 0x14u)) {
        opd2404_wifi_wow_scan_fn_caps(ops, ctx, kOpdWifiMmioCfg, &out->ep);
    }
    out->valid = true;
    return out->ep.vid_did == 0x110717cbu;
}

// Plan 2a Keep-Link PCIe suspend sequence (invoked AFTER MHI M0 -> M3 succeeds).
// Never touches PERST#, WLAN_EN, BT_EN, PARF_LTSSM_EN, GCC clocks, or GDSCs.
static inline bool opd2404_wifi_keeplink_pci_suspend(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx,
    bool enter_d3hot, bool enable_aspm_l1,
    struct opd2404_wifi_keeplink_pci_state *saved)
{
    if (!ops || !ops->read32 || !ops->write32 || !ops->sleep_ms || !saved) return false;
    memset(saved, 0, sizeof(*saved));

    if (!opd2404_wifi_pcie_mmio_ready(ops, ctx)) return false;
    const uint32_t dbg = ops->read32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_PORT_DEBUG0_OFF);
    if (dbg == 0xffffffffu || ((dbg & 0x3fu) != 0x11u && (dbg & 0x3fu) != 0x14u)) return false;

    struct opd2404_wifi_pcie_fn_caps ep;
    struct opd2404_wifi_pcie_fn_caps rp;
    opd2404_wifi_wow_scan_fn_caps(ops, ctx, kOpdWifiMmioCfg, &ep);
    opd2404_wifi_wow_scan_fn_caps(ops, ctx, kOpdWifiMmioDbi, &rp);
    if (ep.vid_did != 0x110717cbu) return false;

    saved->ep_pm_off = ep.pm_cap_off;
    saved->ep_pcie_off = ep.pcie_cap_off;
    saved->rp_pcie_off = rp.pcie_cap_off;
    saved->ep_cmd = ops->read32(ctx, kOpdWifiMmioCfg, OPD2404_WIFI_DBI_CMD_OFF);
    saved->ep_pmcsr = ep.pm_csr;
    saved->ep_lnkctl = ep.lnk_ctl_sta;
    saved->rp_lnkctl = rp.lnk_ctl_sta;
    saved->parf_pm_ctrl = ops->read32(ctx, kOpdWifiMmioParf, OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF);
    if (saved->ep_cmd == 0xffffffffu || saved->parf_pm_ctrl == 0xffffffffu) return false;

    // Optional ASPM L1 enable (only if both RP and EP advertise L1 support in LNKCAP).
    if (enable_aspm_l1 && ep.pcie_cap_off && rp.pcie_cap_off &&
        (ep.lnk_cap & OPD2404_PCI_EXP_LNKCAP_ASPMS_L1) &&
        (rp.lnk_cap & OPD2404_PCI_EXP_LNKCAP_ASPMS_L1)) {
        // Clear PARF_PM_CTRL.REQ_NOT_ENTR_L1 so SM8650 RC permits L1 entry.
        saved->aspm_l1_written = true;
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioParf, OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF,
                                  OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1, 0u)) {
            return false;
        }
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioDbi,
                                  rp.pcie_cap_off + OPD2404_PCI_EXP_LNKCTL_OFF,
                                  OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK,
                                  OPD2404_PCI_EXP_LNKCTL_ASPM_L1)) {
            return false;
        }
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioCfg,
                                  ep.pcie_cap_off + OPD2404_PCI_EXP_LNKCTL_OFF,
                                  OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK,
                                  OPD2404_PCI_EXP_LNKCTL_ASPM_L1)) {
            return false;
        }
        saved->enabled_aspm_l1 = true;
    }

    // Optional PCIe D3hot transition on Endpoint PMCSR (retains link & MHI M3 context).
    if (enter_d3hot) {
        if (!ep.pm_cap_off) return false;
        uint32_t pmcsr = ops->read32(ctx, kOpdWifiMmioCfg, ep.pm_cap_off + OPD2404_PCI_PM_CTRL_OFF);
        if (pmcsr == 0xffffffffu) return false;
        // Clear any stale W1C PME_Status, enable PME if D3hot PME is supported, set D3hot (3).
        pmcsr = (pmcsr & ~OPD2404_PCI_PM_CTRL_STATE_MASK) |
                OPD2404_PCI_PM_CTRL_D3HOT |
                OPD2404_PCI_PM_CTRL_PME_STATUS;
        if (ep.pm_cap & OPD2404_PCI_PM_CAP_PME_D3HOT) {
            pmcsr |= OPD2404_PCI_PM_CTRL_PME_ENABLE;
        }
        saved->d3hot_written = true;
        ops->write32(ctx, kOpdWifiMmioCfg, ep.pm_cap_off + OPD2404_PCI_PM_CTRL_OFF, pmcsr);
        ops->sleep_ms(ctx, 1u);
        const uint32_t verify = ops->read32(ctx, kOpdWifiMmioCfg, ep.pm_cap_off + OPD2404_PCI_PM_CTRL_OFF);
        if (verify == 0xffffffffu || (verify & OPD2404_PCI_PM_CTRL_STATE_MASK) != OPD2404_PCI_PM_CTRL_D3HOT) {
            return false;
        }
        saved->entered_d3hot = true;
    }

    saved->valid = true;
    return true;
}

// Plan 2a Keep-Link PCIe resume sequence (invoked BEFORE MHI M3 -> M0).
// Returns false on any link/GDSC/D0 anomaly so caller falls back to full cold retrain.
static inline bool opd2404_wifi_keeplink_pci_resume(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx,
    const struct opd2404_wifi_keeplink_pci_state *saved)
{
    if (!ops || !ops->read32 || !ops->write32 || !ops->sleep_ms || !saved || !saved->valid) {
        return false;
    }
    if (!opd2404_wifi_pcie_mmio_ready(ops, ctx)) return false;

    if (saved->entered_d3hot) {
        if (!saved->ep_pm_off) return false;
        uint32_t pmcsr = ops->read32(ctx, kOpdWifiMmioCfg, saved->ep_pm_off + OPD2404_PCI_PM_CTRL_OFF);
        if (pmcsr == 0xffffffffu) return false;
        // Return to D0, clear PME_Enable, W1C clear PME_Status.
        pmcsr = (pmcsr & ~(OPD2404_PCI_PM_CTRL_STATE_MASK | OPD2404_PCI_PM_CTRL_PME_ENABLE)) |
                OPD2404_PCI_PM_CTRL_D0 |
                OPD2404_PCI_PM_CTRL_PME_STATUS;
        ops->write32(ctx, kOpdWifiMmioCfg, saved->ep_pm_off + OPD2404_PCI_PM_CTRL_OFF, pmcsr);
        // PCIe Base Spec D3hot -> D0 internal recovery minimum delay (10 ms),
        // followed by bounded polling up to 20 ms for PMCSR state == D0.
        ops->sleep_ms(ctx, 10u);
        bool in_d0 = false;
        for (unsigned i = 0; i < 20u; ++i) {
            const uint32_t after = ops->read32(ctx, kOpdWifiMmioCfg, saved->ep_pm_off + OPD2404_PCI_PM_CTRL_OFF);
            if (after != 0xffffffffu && (after & OPD2404_PCI_PM_CTRL_STATE_MASK) == OPD2404_PCI_PM_CTRL_D0) {
                in_d0 = true;
                break;
            }
            ops->sleep_ms(ctx, 1u);
        }
        if (!in_d0) return false;
    }

    if (saved->enabled_aspm_l1) {
        if (saved->ep_pcie_off) {
            if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioCfg,
                                      saved->ep_pcie_off + OPD2404_PCI_EXP_LNKCTL_OFF,
                                      OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK,
                                      saved->ep_lnkctl & OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK)) {
                return false;
            }
        }
        if (saved->rp_pcie_off) {
            if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioDbi,
                                      saved->rp_pcie_off + OPD2404_PCI_EXP_LNKCTL_OFF,
                                      OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK,
                                      saved->rp_lnkctl & OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK)) {
                return false;
            }
        }
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioParf, OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF,
                                  OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1,
                                  saved->parf_pm_ctrl & OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1)) {
            return false;
        }
    }

    // Wait up to 50 ms for LTSSM to confirm active L0 (0x11) BEFORE touching EP config/MHI BAR0.
    bool in_l0 = false;
    for (unsigned i = 0; i < 50u; ++i) {
        const uint32_t dbg = ops->read32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_PORT_DEBUG0_OFF);
        if (dbg != 0xffffffffu && (dbg & 0x3fu) == 0x11u) {
            in_l0 = true;
            break;
        }
        ops->sleep_ms(ctx, 1u);
    }
    if (!in_l0) return false;

    // Ensure Endpoint ID is reachable and Bus Master + Memory Space remain enabled.
    const uint32_t ep_id = ops->read32(ctx, kOpdWifiMmioCfg, 0x00u);
    if (ep_id != 0x110717cbu) return false;
    const uint32_t want_cmd = (saved->ep_cmd & 0xffffu) | 6u;
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioCfg, OPD2404_WIFI_DBI_CMD_OFF, 0xffffu, want_cmd)) {
        return false;
    }

    // Give WCN7850 MHI/PCIe logic a brief settle window after D3hot -> D0 + L0.
    if (saved->entered_d3hot) {
        ops->sleep_ms(ctx, 5u);
    }
    return true;
}

// Recovery-safe D0 + L0 confirmation BEFORE any cold teardown touches EP BAR0.
// Unlike opd2404_wifi_keeplink_pci_resume(), this does NOT require saved->valid
// so partial/failed D3hot or ASPM transitions (d3hot_written/aspm_l1_written)
// are still explicitly recovered and verified back to D0 + L0.
// Returns true ONLY when EP is verified in D0 + active L0 with Memory Space enabled.
static inline bool opd2404_wifi_keeplink_pci_ensure_d0(
    const struct opd2404_wifi_pci_hw_ops *ops, void *ctx,
    const struct opd2404_wifi_keeplink_pci_state *saved)
{
    if (!ops || !ops->read32 || !ops->write32 || !ops->sleep_ms) {
        return false;
    }
    if (!opd2404_wifi_pcie_mmio_ready(ops, ctx)) return false;

    const bool touched_d3 = saved && (saved->d3hot_written || saved->entered_d3hot);
    const bool touched_l1 = saved && (saved->aspm_l1_written || saved->enabled_aspm_l1);

    if (touched_d3) {
        if (!saved->ep_pm_off) return false;
        uint32_t pmcsr = ops->read32(ctx, kOpdWifiMmioCfg, saved->ep_pm_off + OPD2404_PCI_PM_CTRL_OFF);
        if (pmcsr == 0xffffffffu) return false;
        if ((pmcsr & OPD2404_PCI_PM_CTRL_STATE_MASK) != OPD2404_PCI_PM_CTRL_D0 ||
            (pmcsr & (OPD2404_PCI_PM_CTRL_PME_ENABLE | OPD2404_PCI_PM_CTRL_PME_STATUS)) != 0u) {
            pmcsr = (pmcsr & ~(OPD2404_PCI_PM_CTRL_STATE_MASK | OPD2404_PCI_PM_CTRL_PME_ENABLE)) |
                    OPD2404_PCI_PM_CTRL_D0 |
                    OPD2404_PCI_PM_CTRL_PME_STATUS;
            ops->write32(ctx, kOpdWifiMmioCfg, saved->ep_pm_off + OPD2404_PCI_PM_CTRL_OFF, pmcsr);
            ops->sleep_ms(ctx, 10u);
        }
        bool in_d0 = false;
        for (unsigned i = 0; i < 20u; ++i) {
            const uint32_t after = ops->read32(ctx, kOpdWifiMmioCfg, saved->ep_pm_off + OPD2404_PCI_PM_CTRL_OFF);
            if (after != 0xffffffffu && (after & OPD2404_PCI_PM_CTRL_STATE_MASK) == OPD2404_PCI_PM_CTRL_D0) {
                in_d0 = true;
                break;
            }
            ops->sleep_ms(ctx, 1u);
        }
        if (!in_d0) return false;
    }

    if (touched_l1) {
        if (saved->ep_pcie_off) {
            if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioCfg,
                                      saved->ep_pcie_off + OPD2404_PCI_EXP_LNKCTL_OFF,
                                      OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK,
                                      saved->ep_lnkctl & OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK)) {
                return false;
            }
        }
        if (saved->rp_pcie_off) {
            if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioDbi,
                                      saved->rp_pcie_off + OPD2404_PCI_EXP_LNKCTL_OFF,
                                      OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK,
                                      saved->rp_lnkctl & OPD2404_PCI_EXP_LNKCTL_ASPMC_MASK)) {
                return false;
            }
        }
        if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioParf, OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF,
                                  OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1,
                                  saved->parf_pm_ctrl & OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1)) {
            return false;
        }
    }

    bool in_l0 = false;
    for (unsigned i = 0; i < 50u; ++i) {
        const uint32_t dbg = ops->read32(ctx, kOpdWifiMmioDbi, OPD2404_WIFI_DBI_PORT_DEBUG0_OFF);
        if (dbg != 0xffffffffu && (dbg & 0x3fu) == 0x11u) {
            in_l0 = true;
            break;
        }
        ops->sleep_ms(ctx, 1u);
    }
    if (!in_l0) return false;

    const uint32_t ep_id = ops->read32(ctx, kOpdWifiMmioCfg, 0x00u);
    if (ep_id != 0x110717cbu) return false;
    const uint16_t pm_off = saved ? saved->ep_pm_off : 0u;
    if (pm_off != 0u) {
        const uint32_t pmcsr = ops->read32(ctx, kOpdWifiMmioCfg, pm_off + OPD2404_PCI_PM_CTRL_OFF);
        if (pmcsr == 0xffffffffu || (pmcsr & OPD2404_PCI_PM_CTRL_STATE_MASK) != OPD2404_PCI_PM_CTRL_D0) {
            return false;
        }
    }
    const uint32_t cur_cmd = ops->read32(ctx, kOpdWifiMmioCfg, OPD2404_WIFI_DBI_CMD_OFF);
    if (cur_cmd == 0xffffffffu) return false;
    const uint32_t base_cmd = (saved && saved->ep_cmd != 0u && saved->ep_cmd != 0xffffffffu)
        ? (saved->ep_cmd & 0xffffu) : (cur_cmd & 0xffffu);
    if (!opd2404_wifi_hw_bits(ops, ctx, kOpdWifiMmioCfg, OPD2404_WIFI_DBI_CMD_OFF, 0xffffu, base_cmd | 6u)) {
        return false;
    }
    if (touched_d3) {
        ops->sleep_ms(ctx, 5u);
    }
    return true;
}

// macOS 27.3 (26C62) IO80211Family WoW / Offload IOCTL IDs and exact wire lengths
// verified against out/device-integrated/cache/kernelcache.decompressed.
enum {
    kOpdWifiIocWowParameters     = 69,   // 0x045, exact req_len = 15064 (0x3ad8)
    kOpdWifiIocWowEnabled        = 70,   // 0x046, exact req_len = 8 ({u32 version, u32 state})
    kOpdWifiIocWowTest           = 88,   // 0x058
    kOpdWifiIocOffloadScanning   = 176,  // 0x0b0
    kOpdWifiIocOffloadRsn        = 177,  // 0x0b1
    kOpdWifiIocOffloadCountry    = 178,  // 0x0b2
    kOpdWifiIocOffloadKeepalive  = 179,  // 0x0b3
    kOpdWifiIocOffloadArpNdp     = 180,  // 0x0b4
    kOpdWifiIocOffloadArp        = 191,  // 0x0bf, exact req_len = 24 (0x18)
    kOpdWifiIocOffloadNdp        = 192,  // 0x0c0, exact req_len = 72 (0x48)
    kOpdWifiIocOffloadTcpKaEn    = 265,  // 0x109, exact req_len = 8 (Skywalk-backed; deferred in 2b-1)
    kOpdWifiIocPmMode            = 392,  // 0x188
    kOpdWifiIocWowLpasConfig     = 496,  // 0x1f0
    kOpdWifiIocWowLowPowerMode   = 498,  // 0x1f2
    kOpdWifiIocWclAssocSleep     = 504,  // 0x1f8
    kOpdWifiIocSystemSleepConfig = 535,  // 0x217
};

#define OPD2404_WIFI_WOW_PARAMS_BYTES        15064u
#define OPD2404_WIFI_WOW_PARAMS_FLAG0_OFF    15056u
#define OPD2404_WIFI_WOW_PARAMS_FLAG1_OFF    15060u
#define OPD2404_WIFI_WOW_ENABLED_BYTES       8u
#define OPD2404_WIFI_OFFLOAD_ARP_BYTES       24u
#define OPD2404_WIFI_OFFLOAD_NDP_BYTES       72u
#define OPD2404_WIFI_OFFLOAD_TCPKA_BYTES     8u

static inline bool opd2404_wifi_wow_pack_enabled(
    uint8_t out[OPD2404_WIFI_WOW_ENABLED_BYTES], bool enabled)
{
    if (!out) return false;
    const uint32_t words[2] = { 0u, enabled ? 1u : 0u };
    memcpy(out, words, sizeof(words));
    return true;
}

static inline bool opd2404_wifi_wow_pack_params(
    uint8_t *buf, size_t len, bool flag0, bool flag1)
{
    if (!buf || len < OPD2404_WIFI_WOW_PARAMS_BYTES) return false;
    memset(buf, 0, OPD2404_WIFI_WOW_PARAMS_BYTES);
    const uint32_t f0 = flag0 ? 1u : 0u;
    const uint32_t f1 = flag1 ? 1u : 0u;
    memcpy(buf + OPD2404_WIFI_WOW_PARAMS_FLAG0_OFF, &f0, sizeof(f0));
    memcpy(buf + OPD2404_WIFI_WOW_PARAMS_FLAG1_OFF, &f1, sizeof(f1));
    return true;
}

static inline unsigned opd2404_wifi_wow_format_report(
    char *buf, size_t cap,
    const struct opd2404_wifi_wow_fw_caps *fw,
    const struct opd2404_wifi_wow_pcie_probe *pcie,
    const struct opd2404_wifi_wow_stats *st)
{
    if (!buf || cap == 0u) return 0u;
    const int n = snprintf(buf, cap,
        "OPD2404 WiFi WoW: mode=%d gate_reason=%d kl=(att=%u ok=%u fb=%u m3_err=%u pci_err=%u res_err=%u m3_rc=%d m0_rc=%d susp_ms=%u wake_ms=%u wow_wakes=%u ipv4=%u.%u.%u.%u)\n"
        "OPD2404 WiFi WoW FW: valid=%u wmi_wow=%u hw_susp=%u wow_c=%u mhi_st=%u mhi_ee=%u svc_cnt=%u svc0=%016llx svc1=%016llx svc2=%016llx svc3=%016llx svc4=%016llx svc5=%016llx svc6=%016llx svc7=%016llx\n"
        "OPD2404 WiFi WoW PCIe: valid=%u mmio=%u gdsc=%08x,%08x ltssm_dbg=%08x parf=(sys=%08x pm=%08x ltssm=%08x)\n"
        "OPD2404 WiFi WoW EP: vid=%08x cmd=%04x pm=@%x(%08x/%08x) exp=@%x(lcap=%08x lctl=%08x dc2=%08x) l1ss=@%x(%08x/%08x/%08x) aer=@%x ltr=@%x\n"
        "OPD2404 WiFi WoW RP: vid=%08x cmd=%04x pm=@%x(%08x/%08x) exp=@%x(lcap=%08x lctl=%08x dc2=%08x) l1ss=@%x(%08x/%08x/%08x) aer=@%x ltr=@%x\n"
        "OPD2404 WiFi WoW GPIO: g94=%08x/%08x g95=%08x/%08x g96=%08x/%08x\n",
        st ? st->mode : 0,
        st ? st->last_gate_reason : 0,
        st ? st->kl_attempts : 0u,
        st ? st->kl_ok : 0u,
        st ? st->kl_fallbacks : 0u,
        st ? st->kl_m3_errors : 0u,
        st ? st->kl_pci_errors : 0u,
        st ? st->kl_resume_errors : 0u,
        st ? st->last_m3_rc : 0,
        st ? st->last_m0_rc : 0,
        st ? st->kl_last_suspend_ms : 0u,
        st ? st->kl_last_resume_ms : 0u,
        st ? st->kl_wow_wakes : 0u,
        st ? st->ipv4[0] : 0u,
        st ? st->ipv4[1] : 0u,
        st ? st->ipv4[2] : 0u,
        st ? st->ipv4[3] : 0u,
        fw && fw->valid ? 1u : 0u,
        fw && fw->wmi_wow_supported ? 1u : 0u,
        fw && fw->hw_supports_suspend ? 1u : 0u,
        fw && fw->wow_compiled ? 1u : 0u,
        fw ? fw->mhi_state : 0u,
        fw ? fw->mhi_ee : 0u,
        fw ? fw->svc_words_count : 0u,
        (unsigned long long)(fw ? fw->svc_map[0] : 0ull),
        (unsigned long long)(fw ? fw->svc_map[1] : 0ull),
        (unsigned long long)(fw ? fw->svc_map[2] : 0ull),
        (unsigned long long)(fw ? fw->svc_map[3] : 0ull),
        (unsigned long long)(fw ? fw->svc_map[4] : 0ull),
        (unsigned long long)(fw ? fw->svc_map[5] : 0ull),
        (unsigned long long)(fw ? fw->svc_map[6] : 0ull),
        (unsigned long long)(fw ? fw->svc_map[7] : 0ull),
        pcie && pcie->valid ? 1u : 0u,
        pcie && pcie->mmio_ready ? 1u : 0u,
        pcie ? pcie->core_gdsc : 0u,
        pcie ? pcie->phy_gdsc : 0u,
        pcie ? pcie->ltssm_dbg : 0u,
        pcie ? pcie->parf_sys_ctrl : 0u,
        pcie ? pcie->parf_pm_ctrl : 0u,
        pcie ? pcie->parf_ltssm : 0u,
        pcie ? pcie->ep.vid_did : 0u,
        pcie ? pcie->ep.cmd : 0u,
        pcie ? pcie->ep.pm_cap_off : 0u,
        pcie ? pcie->ep.pm_cap : 0u,
        pcie ? pcie->ep.pm_csr : 0u,
        pcie ? pcie->ep.pcie_cap_off : 0u,
        pcie ? pcie->ep.lnk_cap : 0u,
        pcie ? pcie->ep.lnk_ctl_sta : 0u,
        pcie ? pcie->ep.dev_cap2 : 0u,
        pcie ? pcie->ep.l1ss_ext_off : 0u,
        pcie ? pcie->ep.l1ss_cap : 0u,
        pcie ? pcie->ep.l1ss_ctl1 : 0u,
        pcie ? pcie->ep.l1ss_ctl2 : 0u,
        pcie ? pcie->ep.aer_ext_off : 0u,
        pcie ? pcie->ep.ltr_ext_off : 0u,
        pcie ? pcie->rp.vid_did : 0u,
        pcie ? pcie->rp.cmd : 0u,
        pcie ? pcie->rp.pm_cap_off : 0u,
        pcie ? pcie->rp.pm_cap : 0u,
        pcie ? pcie->rp.pm_csr : 0u,
        pcie ? pcie->rp.pcie_cap_off : 0u,
        pcie ? pcie->rp.lnk_cap : 0u,
        pcie ? pcie->rp.lnk_ctl_sta : 0u,
        pcie ? pcie->rp.dev_cap2 : 0u,
        pcie ? pcie->rp.l1ss_ext_off : 0u,
        pcie ? pcie->rp.l1ss_cap : 0u,
        pcie ? pcie->rp.l1ss_ctl1 : 0u,
        pcie ? pcie->rp.l1ss_ctl2 : 0u,
        pcie ? pcie->rp.aer_ext_off : 0u,
        pcie ? pcie->rp.ltr_ext_off : 0u,
        pcie ? pcie->gpio94_cfg : 0u,
        pcie ? pcie->gpio94_io : 0u,
        pcie ? pcie->gpio95_cfg : 0u,
        pcie ? pcie->gpio95_io : 0u,
        pcie ? pcie->gpio96_cfg : 0u,
        pcie ? pcie->gpio96_io : 0u);
    if (n <= 0 || (size_t)n >= cap) return 0u;
    return (unsigned)n;
}

#endif // !OPD2404_WIFI_WOW_BRIDGE_ONLY

#ifdef __cplusplus
}
#endif
