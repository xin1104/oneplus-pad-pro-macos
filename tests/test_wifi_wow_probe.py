# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2404 Plan 2 (WoW / Keep-Link) Probe 1 & Plan 2a host unit tests."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CC = next((shutil.which(name) for name in ("clang", "gcc", "cc") if shutil.which(name)), None)
CXX = next((shutil.which(name) for name in ("clang++", "g++", "c++") if shutil.which(name)), None)


HOST_C_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "package/PadWifiWow.h"

struct mock_hw {
    uint32_t cfg[0x400];
    uint32_t dbi[0x400];
    uint32_t parf[0x500];
    uint32_t gcc[0x1c000];
    uint32_t perst[0xc00]; // Covers GPIO 94 (+0x0), GPIO 95 (+0x1000), GPIO 96 (+0x2000)
    uint32_t wlan_en[8];
    uint32_t writes_perst;
    uint32_t writes_wlan_en;
    uint32_t writes_gcc;
    uint32_t writes_ltssm;
    uint32_t reads_pci;
    uint32_t writes_pci;
    uint32_t total_sleep_ms;
    bool d3hot_stuck;
    bool d0_stuck;
    bool resume_ltssm_stuck;
};

static uint32_t mock_read32(void *raw, int space, uint32_t off)
{
    struct mock_hw *hw = (struct mock_hw *)raw;
    const uint32_t idx = off / 4u;
    switch (space) {
    case kOpdWifiMmioCfg:    hw->reads_pci++; return idx < 0x400 ? hw->cfg[idx] : 0xffffffffu;
    case kOpdWifiMmioDbi:    hw->reads_pci++; return idx < 0x400 ? hw->dbi[idx] : 0xffffffffu;
    case kOpdWifiMmioParf:   hw->reads_pci++; return idx < 0x500 ? hw->parf[idx] : 0xffffffffu;
    case kOpdWifiMmioGcc:    return idx < 0x1c000 ? hw->gcc[idx] : 0xffffffffu;
    case kOpdWifiMmioPerst:  return idx < 0xc00 ? hw->perst[idx] : 0xffffffffu;
    case kOpdWifiMmioWlanEn: return idx < 8 ? hw->wlan_en[idx] : 0xffffffffu;
    default: return 0xffffffffu;
    }
}

static void mock_write32(void *raw, int space, uint32_t off, uint32_t val)
{
    struct mock_hw *hw = (struct mock_hw *)raw;
    const uint32_t idx = off / 4u;
    switch (space) {
    case kOpdWifiMmioCfg:
        hw->writes_pci++;
        assert(idx < 0x400);
        if (off == 0x44u) {
            if (hw->d3hot_stuck && (val & 3u) == 3u) {
                val = (val & ~3u);
            }
            if (hw->d0_stuck && (val & 3u) == 0u) {
                val = (val & ~3u) | 3u;
            }
            /* W1C PME_Status bit 15 */
            if (val & OPD2404_PCI_PM_CTRL_PME_STATUS) {
                val &= ~OPD2404_PCI_PM_CTRL_PME_STATUS;
            }
        }
        hw->cfg[idx] = val;
        break;
    case kOpdWifiMmioDbi:
        hw->writes_pci++;
        assert(idx < 0x400);
        hw->dbi[idx] = val;
        break;
    case kOpdWifiMmioParf:
        hw->writes_pci++;
        assert(idx < 0x500);
        if (off == OPD2404_WIFI_PARF_LTSSM_OFF) hw->writes_ltssm++;
        hw->parf[idx] = val;
        break;
    case kOpdWifiMmioGcc:
        hw->writes_gcc++;
        assert(idx < 0x1c000);
        hw->gcc[idx] = val;
        break;
    case kOpdWifiMmioPerst:
        hw->writes_perst++;
        assert(idx < 0xc00);
        hw->perst[idx] = val;
        break;
    case kOpdWifiMmioWlanEn:
        hw->writes_wlan_en++;
        assert(idx < 8);
        hw->wlan_en[idx] = val;
        break;
    default:
        assert(0 && "unexpected write space");
    }
}

static void mock_sleep_ms(void *raw, uint32_t ms)
{
    struct mock_hw *hw = (struct mock_hw *)raw;
    hw->total_sleep_ms += ms;
    if (!hw->resume_ltssm_stuck && (hw->dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] & 0x3fu) == 0x14u) {
        hw->dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x11u;
    }
}

static void init_live_pcie(struct mock_hw *hw)
{
    memset(hw, 0, sizeof(*hw));
    /* GCC Core/PHY GDSC active, VOTE0 + VOTE8 set, 4 branch CBCRs unhalted (bit 31 == 0) */
    hw->gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = (1u << 31);
    hw->gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] = (1u << 31);
    hw->gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = OPD2404_WIFI_GCC_VOTE0_MASK;
    hw->gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] = OPD2404_WIFI_GCC_VOTE8_MASK;

    /* PARF registers */
    hw->parf[OPD2404_WIFI_WOW_PARF_SYS_CTRL_OFF / 4u] = 0x0000365eu;
    hw->parf[OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF / 4u] = OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1;
    hw->parf[OPD2404_WIFI_WOW_PARF_LTSSM_OFF / 4u] = OPD2404_WIFI_PARF_LTSSM_EN;

    /* GPIO 94 (PERST# high), 95 (CLKREQ func 1), 96 (WAKE# input) */
    hw->perst[OPD2404_WIFI_WOW_GPIO94_CFG_OFF / 4u] = 0x201u;
    hw->perst[OPD2404_WIFI_WOW_GPIO94_IO_OFF / 4u] = 0x3u;
    hw->perst[OPD2404_WIFI_WOW_GPIO95_CFG_OFF / 4u] = 0x7u;
    hw->perst[OPD2404_WIFI_WOW_GPIO95_IO_OFF / 4u] = 0x1u;
    hw->perst[OPD2404_WIFI_WOW_GPIO96_CFG_OFF / 4u] = 0x3u;
    hw->perst[OPD2404_WIFI_WOW_GPIO96_IO_OFF / 4u] = 0x1u;

    /* Root Port DBI: VID/DID + Cap chain PM@0x40 -> MSI@0x50 -> PCIe@0x70, ExtCap AER@0x100 -> L1SS@0x150 */
    hw->dbi[0x00 / 4u] = 0x011017cbu;
    hw->dbi[0x04 / 4u] = 0x0006u;
    hw->dbi[0x34 / 4u] = 0x40u;
    hw->dbi[0x40 / 4u] = 0x78035001u; /* ID=0x01, next=0x50, PME D3hot */
    hw->dbi[0x44 / 4u] = 0x00000008u; /* D0 */
    hw->dbi[0x50 / 4u] = 0x00807005u; /* ID=0x05, next=0x70 */
    hw->dbi[0x70 / 4u] = 0x00420010u; /* ID=0x10, next=0 */
    hw->dbi[(0x70 + 0x0c) / 4u] = OPD2404_PCI_EXP_LNKCAP_ASPMS_L1 | OPD2404_PCI_EXP_LNKCAP_CLKPM;
    hw->dbi[(0x70 + 0x10) / 4u] = 0x00000040u; /* ASPM off initially */
    hw->dbi[0x100 / 4u] = (0x150u << 20) | 0x00010001u; /* AER -> 0x150 */
    hw->dbi[0x150 / 4u] = (0x000u << 20) | 0x0001001eu; /* L1SS */
    hw->dbi[0x154 / 4u] = 0x0000001fu;
    hw->dbi[0x158 / 4u] = 0x00000000u;
    hw->dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x11u; /* L0 */

    /* WCN7850 Endpoint CFG: VID/DID 17cb:1107, PM@0x40 -> MSI@0x50 -> PCIe@0x70, ExtCap AER@0x100 -> LTR@0x148 -> L1SS@0x158 */
    hw->cfg[0x00 / 4u] = 0x110717cbu;
    hw->cfg[0x04 / 4u] = 0x0006u;
    hw->cfg[0x34 / 4u] = 0x40u;
    hw->cfg[0x40 / 4u] = OPD2404_PCI_PM_CAP_PME_D3HOT | 0x00035001u;
    hw->cfg[0x44 / 4u] = 0x00000008u; /* D0 */
    hw->cfg[0x50 / 4u] = 0x00807005u;
    hw->cfg[0x70 / 4u] = 0x00020010u;
    hw->cfg[(0x70 + 0x0c) / 4u] = OPD2404_PCI_EXP_LNKCAP_ASPMS_L1 | OPD2404_PCI_EXP_LNKCAP_CLKPM;
    hw->cfg[(0x70 + 0x10) / 4u] = 0x00000000u;
    hw->cfg[(0x70 + 0x24) / 4u] = 0x00000800u; /* LTR supported */
    hw->cfg[0x100 / 4u] = (0x148u << 20) | 0x00010001u;
    hw->cfg[0x148 / 4u] = (0x158u << 20) | 0x00010018u;
    hw->cfg[0x158 / 4u] = (0x000u << 20) | 0x0001001eu;
    hw->cfg[0x15c / 4u] = 0x0000001fu;
    hw->cfg[0x160 / 4u] = 0x0000000au;
    hw->cfg[0x164 / 4u] = 0x00000002u;
}

static void test_gate_policy(void)
{
    struct opd2404_wifi_wow_gate_input base = {
        .mode = kOpdWifiWowModeKeepLink,
        .published = true,
        .linked = true,
        .fw_restarting = false,
        .awdl_active = false,
        .cx_stays_on = true,
        .pcie_l0_healthy = true,
        .mhi_hooks_ready = true,
        .msi_ready = true,
        .gpio96_high = true,
    };
    int reason = -1;
    assert(opd2404_wifi_choose_sleep_action(&base, &reason) == kOpdWifiSleepActionKeepLink);
    assert(reason == kOpdWifiWowReasonOk);

    /* Mode 0 (default) always chooses legacy power-down regardless of MSI/GPIO96 state */
    struct opd2404_wifi_wow_gate_input t = base;
    t.mode = kOpdWifiWowModePowerDown;
    t.msi_ready = false;
    t.gpio96_high = false;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonModeOff);

    /* M4 / CXPC (cx_stays_on == false) MUST fall back to power-down */
    t = base;
    t.cx_stays_on = false;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonCxCollapse);

    /* Unlinked, AWDL active, FW restarting, or non-L0 MUST fall back */
    t = base; t.linked = false;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonNotLinked);

    t = base; t.awdl_active = true;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonAwdlActive);

    t = base; t.fw_restarting = true;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonFwRestarting);

    t = base; t.pcie_l0_healthy = false;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonLinkNotL0);

    /* B-P0-2 / B-P0-1 pre-gates: MSI unavailable or GPIO 96 resting low MUST refuse Keep-Link */
    t = base; t.msi_ready = false;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonMsiNotReady);

    t = base; t.gpio96_high = false;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionPowerDown);
    assert(reason == kOpdWifiWowReasonGpio96Low);

    /* Mode 0 / 1 / 2 (PowerDown / Keep-Link D0 / Keep-Link D3hot) config mapping */
    const struct opd2404_wifi_wow_mode_cfg c0 = opd2404_wifi_wow_mode_config(kOpdWifiWowModePowerDown);
    assert(c0.wmi_flags == 0u && !c0.enter_d3hot && !c0.enable_aspm_l1 && !c0.arm_spi_wake);
    const struct opd2404_wifi_wow_mode_cfg c1 = opd2404_wifi_wow_mode_config(kOpdWifiWowModeKeepLink);
    assert((c1.wmi_flags & (OPD2404_WOW_F_ENABLE_WMI | OPD2404_WOW_F_QUIESCE_HIF |
                            OPD2404_WOW_F_ARM_MAGIC | OPD2404_WOW_F_ARP_OFFLOAD |
                            OPD2404_WOW_F_KEEPALIVE | OPD2404_WOW_F_ARM_PATTERN)) != 0u);
    assert(!c1.enter_d3hot && !c1.enable_aspm_l1 && c1.arm_spi_wake);
    const struct opd2404_wifi_wow_mode_cfg c2 = opd2404_wifi_wow_mode_config(kOpdWifiWowModeKeepLinkD3Hot);
    assert(c2.wmi_flags == c1.wmi_flags && c2.enter_d3hot && !c2.enable_aspm_l1 && c2.arm_spi_wake);
    t = base; t.mode = kOpdWifiWowModeKeepLinkD3Hot;
    assert(opd2404_wifi_choose_sleep_action(&t, &reason) == kOpdWifiSleepActionKeepLink);
}

static void test_probe1_and_guards(void)
{
    static struct mock_hw hw;
    static const struct opd2404_wifi_pci_hw_ops ops = { mock_read32, mock_write32, mock_sleep_ms };
    struct opd2404_wifi_wow_pcie_probe p;

    init_live_pcie(&hw);
    assert(opd2404_wifi_wow_probe_pcie_seq(&ops, &hw, &p));
    assert(p.valid && p.mmio_ready);
    assert(p.ep.vid_did == 0x110717cbu);
    assert(p.ep.pm_cap_off == 0x40u && p.ep.msi_cap_off == 0x50u && p.ep.pcie_cap_off == 0x70u);
    assert(p.ep.aer_ext_off == 0x100u && p.ep.ltr_ext_off == 0x148u && p.ep.l1ss_ext_off == 0x158u);
    assert(p.ep.l1ss_cap == 0x1fu && p.ep.l1ss_ctl1 == 0xau && p.ep.l1ss_ctl2 == 0x2u);
    assert(p.rp.pm_cap_off == 0x40u && p.rp.pcie_cap_off == 0x70u && p.rp.l1ss_ext_off == 0x150u);
    assert(p.gpio96_cfg == 0x3u && p.gpio96_io == 0x1u);
    assert(hw.writes_perst == 0u && hw.writes_wlan_en == 0u && hw.writes_gcc == 0u && hw.writes_ltssm == 0u);

    /* Guard: if a GCC branch clock is halted, Probe 1 must NOT touch DBI/CFG/PARF */
    hw.gcc[OPD2404_WIFI_GCC_CFG_AHB_CBCR / 4u] = (1u << 31);
    hw.reads_pci = 0u; hw.writes_pci = 0u;
    assert(!opd2404_wifi_wow_probe_pcie_seq(&ops, &hw, &p));
    assert(p.valid && !p.mmio_ready && p.ep.vid_did == 0u && p.rp.vid_did == 0u);
    assert(hw.reads_pci == 0u && hw.writes_pci == 0u);

    /* Guard: if ONLY GCC_VOTE0 is missing (zero or partial), Probe 1 must NOT touch DBI/CFG/PARF */
    init_live_pcie(&hw);
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = 0u;
    assert(!opd2404_wifi_wow_probe_pcie_seq(&ops, &hw, &p));
    assert(p.valid && !p.mmio_ready && p.ep.vid_did == 0u && p.rp.vid_did == 0u);
    assert(hw.reads_pci == 0u && hw.writes_pci == 0u);

    init_live_pcie(&hw);
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = OPD2404_WIFI_GCC_VOTE0_MASK & ~(1u << 12);
    assert(!opd2404_wifi_wow_probe_pcie_seq(&ops, &hw, &p));
    assert(p.valid && !p.mmio_ready && hw.reads_pci == 0u && hw.writes_pci == 0u);

    /* Guard: cyclic capability chain must terminate cleanly without hanging */
    init_live_pcie(&hw);
    hw.cfg[0x40 / 4u] = 0x00004001u; /* Self-loop */
    hw.cfg[0x100 / 4u] = (0x100u << 20) | 0x00010001u; /* ExtCap self-loop */
    assert(opd2404_wifi_wow_probe_pcie_seq(&ops, &hw, &p));
    assert(p.ep.pm_cap_off == 0x40u && p.ep.aer_ext_off == 0x100u);
}

static void test_keeplink_suspend_and_resume(void)
{
    static struct mock_hw hw;
    static const struct opd2404_wifi_pci_hw_ops ops = { mock_read32, mock_write32, mock_sleep_ms };
    struct opd2404_wifi_keeplink_pci_state saved;

    /* 1. Mode 1 (M3 only: no D3hot, no ASPM L1) */
    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, false, false, &saved));
    assert(saved.valid && !saved.entered_d3hot && !saved.enabled_aspm_l1);
    assert((hw.cfg[0x44 / 4u] & 3u) == 0u); /* Still D0 */
    assert(hw.writes_perst == 0u && hw.writes_wlan_en == 0u && hw.writes_gcc == 0u && hw.writes_ltssm == 0u);
    assert(opd2404_wifi_keeplink_pci_resume(&ops, &hw, &saved));

    /* 2. Mode 3 (M3 + D3hot + ASPM L1) */
    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, true, &saved));
    assert(saved.valid && saved.entered_d3hot && saved.enabled_aspm_l1);
    assert((hw.cfg[0x44 / 4u] & 3u) == 3u); /* D3hot */
    assert((hw.cfg[0x44 / 4u] & OPD2404_PCI_PM_CTRL_PME_ENABLE) != 0u);
    assert((hw.cfg[(0x70 + 0x10) / 4u] & 3u) == OPD2404_PCI_EXP_LNKCTL_ASPM_L1);
    assert((hw.dbi[(0x70 + 0x10) / 4u] & 3u) == OPD2404_PCI_EXP_LNKCTL_ASPM_L1);
    assert((hw.parf[OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF / 4u] & OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1) == 0u);
    assert(hw.writes_perst == 0u && hw.writes_wlan_en == 0u && hw.writes_gcc == 0u && hw.writes_ltssm == 0u);

    /* Simulate link resting in L1 (0x14) during sleep, then waking to L0 on resume */
    hw.dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x14u;
    hw.total_sleep_ms = 0u;
    assert(opd2404_wifi_keeplink_pci_resume(&ops, &hw, &saved));
    assert(hw.total_sleep_ms >= 10u); /* PCIe D3hot -> D0 10 ms recovery delay */
    assert((hw.cfg[0x44 / 4u] & 3u) == 0u); /* Back to D0 */
    assert((hw.cfg[0x44 / 4u] & OPD2404_PCI_PM_CTRL_PME_ENABLE) == 0u);
    assert((hw.cfg[(0x70 + 0x10) / 4u] & 3u) == 0u); /* Restored original ASPM */
    assert((hw.parf[OPD2404_WIFI_WOW_PARF_PM_CTRL_OFF / 4u] & OPD2404_WIFI_WOW_PARF_PM_REQ_NO_L1) != 0u);
    assert((hw.cfg[0x04 / 4u] & 6u) == 6u);

    /* 3. Failure paths trigger clean fallback (return false) and mark d3hot_written when PMCSR was touched */
    init_live_pcie(&hw);
    hw.d3hot_stuck = true;
    assert(!opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    assert(!saved.valid && saved.d3hot_written && !saved.entered_d3hot);

    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    hw.d0_stuck = true;
    assert(!opd2404_wifi_keeplink_pci_resume(&ops, &hw, &saved));

    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, false, false, &saved));
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = 0u; /* Unexpected CX/GDSC collapse */
    assert(!opd2404_wifi_keeplink_pci_resume(&ops, &hw, &saved));

    /* Counterfactual: ONLY GCC_VOTE0 missing blocks keep-link suspend & resume with 0 PCIe MMIO */
    init_live_pcie(&hw);
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = OPD2404_WIFI_GCC_VOTE0_MASK & ~(1u << 19);
    assert(!opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    assert(!saved.valid && hw.reads_pci == 0u && hw.writes_pci == 0u);

    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    hw.reads_pci = 0u; hw.writes_pci = 0u;
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = 0u;
    assert(!opd2404_wifi_keeplink_pci_resume(&ops, &hw, &saved));
    assert(hw.reads_pci == 0u && hw.writes_pci == 0u);

    /* B-P0-2: opd2404_wifi_keeplink_pci_ensure_d0() recovers partial/failed D3hot even
     * when saved.valid == false & saved.entered_d3hot == false (unlike pci_resume)! */
    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    saved.valid = false;
    saved.entered_d3hot = false;
    saved.d3hot_written = true;
    assert((hw.cfg[0x44 / 4u] & 3u) == 3u); /* EP actually in D3hot */
    assert(!opd2404_wifi_keeplink_pci_resume(&ops, &hw, &saved)); /* old resume refuses invalid */
    assert(opd2404_wifi_keeplink_pci_ensure_d0(&ops, &hw, &saved));
    assert((hw.cfg[0x44 / 4u] & 3u) == 0u); /* Back to D0 */
    assert((hw.cfg[0x44 / 4u] & OPD2404_PCI_PM_CTRL_PME_ENABLE) == 0u);

    /* B-P0-2: if EP refuses D0 transition or LTSSM fails to return to L0, ensure_d0 returns false
     * so caller isolates EP before software-only nw_wifi_stop() (never touches BAR0 in D3hot). */
    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    hw.d0_stuck = true;
    assert(!opd2404_wifi_keeplink_pci_ensure_d0(&ops, &hw, &saved));

    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    hw.dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x14u;
    hw.resume_ltssm_stuck = true;
    assert(!opd2404_wifi_keeplink_pci_ensure_d0(&ops, &hw, &saved));

    /* B-P0-2: GCC_VOTE0 missing blocks ensure_d0 with 0 PCIe MMIO reads/writes */
    init_live_pcie(&hw);
    assert(opd2404_wifi_keeplink_pci_suspend(&ops, &hw, true, false, &saved));
    hw.reads_pci = 0u; hw.writes_pci = 0u;
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = 0u;
    assert(!opd2404_wifi_keeplink_pci_ensure_d0(&ops, &hw, &saved));
    assert(hw.reads_pci == 0u && hw.writes_pci == 0u);
}

static void test_apple80211_wow_wire_and_report(void)
{
    assert(kOpdWifiIocWowParameters == 69);
    assert(kOpdWifiIocWowEnabled == 70);
    assert(kOpdWifiIocOffloadArp == 191 && OPD2404_WIFI_OFFLOAD_ARP_BYTES == 24u);
    assert(kOpdWifiIocOffloadNdp == 192 && OPD2404_WIFI_OFFLOAD_NDP_BYTES == 72u);
    assert(kOpdWifiIocOffloadTcpKaEn == 265 && OPD2404_WIFI_OFFLOAD_TCPKA_BYTES == 8u);

    uint8_t en[OPD2404_WIFI_WOW_ENABLED_BYTES];
    assert(opd2404_wifi_wow_pack_enabled(en, true));
    uint32_t w[2];
    memcpy(w, en, sizeof(w));
    assert(w[0] == 0u && w[1] == 1u);

    static uint8_t params[OPD2404_WIFI_WOW_PARAMS_BYTES];
    assert(!opd2404_wifi_wow_pack_params(params, 10240u, true, false));
    assert(opd2404_wifi_wow_pack_params(params, sizeof(params), true, true));
    uint32_t f0 = 0, f1 = 0;
    memcpy(&f0, params + OPD2404_WIFI_WOW_PARAMS_FLAG0_OFF, 4u);
    memcpy(&f1, params + OPD2404_WIFI_WOW_PARAMS_FLAG1_OFF, 4u);
    assert(f0 == 1u && f1 == 1u);

    struct opd2404_wifi_wow_fw_caps fw;
    memset(&fw, 0, sizeof(fw));
    fw.valid = true;
    fw.wmi_wow_supported = true;
    fw.svc_words_count = 8u;
    fw.svc_map[0] = (1ull << 13);
    struct opd2404_wifi_wow_pcie_probe pcie;
    memset(&pcie, 0, sizeof(pcie));
    pcie.valid = true;
    pcie.ep.vid_did = 0x110717cbu;
    struct opd2404_wifi_wow_stats st;
    memset(&st, 0, sizeof(st));
    st.mode = kOpdWifiWowModeKeepLink;
    st.kl_ok = 2u;

    char report[2048];
    const unsigned n = opd2404_wifi_wow_format_report(report, sizeof(report), &fw, &pcie, &st);
    assert(n > 0u && n < sizeof(report));
    assert(strstr(report, "wmi_wow=1") != NULL);
    assert(strstr(report, "svc0=0000000000002000") != NULL);
    assert(strstr(report, "vid=110717cb") != NULL);
    assert(strstr(report, "ok=2") != NULL);
}

int main(void)
{
    test_gate_policy();
    test_probe1_and_guards();
    test_keeplink_suspend_and_resume();
    test_apple80211_wow_wire_and_report();
    printf("ok\n");
    return 0;
}
"""


BRIDGE_ONLY_HARNESS = r"""
#define OPD2404_WIFI_WOW_BRIDGE_ONLY
#include "package/PadWifiWow.h"
int main(void)
{
    struct opd2404_wifi_wow_fw_caps c = {0};
    c.valid = true;
    c.svc_map[0] = 0x2000ull;
    return c.valid && c.svc_map[0] == 0x2000ull ? 0 : 1;
}
"""


class TestWifiWowProbe(unittest.TestCase):
    @unittest.skipUnless(CC, "C compiler required")
    def test_c11_host_harness(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "wow_test.c"
            exe = Path(tmp) / "wow_test"
            src.write_text(HOST_C_HARNESS)
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 f"-I{ROOT}", f"-I{ROOT / 'package'}", str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.check_output([str(exe)], text=True).strip()
            self.assertEqual(out, "ok")

    @unittest.skipUnless(CC, "C compiler required")
    def test_bridge_only_freestanding_compat(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "bridge_test.c"
            exe = Path(tmp) / "bridge_test"
            src.write_text(BRIDGE_ONLY_HARNESS)
            subprocess.run(
                [CC, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 f"-I{ROOT}", str(src), "-o", str(exe)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    @unittest.skipUnless(CXX, "C++ compiler required")
    def test_cpp17_header_compile(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "wow_cpp.cpp"
            exe = Path(tmp) / "wow_cpp"
            src.write_text(HOST_C_HARNESS)
            subprocess.run(
                [CXX, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                 f"-I{ROOT}", f"-I{ROOT / 'package'}", str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.check_output([str(exe)], text=True).strip()
            self.assertEqual(out, "ok")

    def test_kernel_and_build_wiring_contracts(self):
        ath12k_py = (ROOT / "scripts/build_pad_ath12k.py").read_text()
        self.assertIn('#include "PadWifiWowBridge.inc"', ath12k_py)
        for sym in (
            "'_opd2404_wifi_wow_fw_probe'",
            "'_opd2404_wifi_wow_suspend'",
            "'_opd2404_wifi_wow_resume'",
            "'_opd2404_wifi_wow_isolate_ep'",
        ):
            self.assertIn(sym, ath12k_py)

        wow_bridge = (ROOT / "package/PadWifiWowBridge.inc").read_text()
        for sym in (
            "opd2404_wifi_wow_fw_probe",
            "opd2404_wifi_wow_suspend",
            "opd2404_wifi_wow_resume",
            "opd2404_wifi_wow_isolate_ep",
            "ATH12K_PCI_FLAG_INIT_DONE",
            "ATH12K_FLAG_CRASH_FLUSH",
            "opd2404_wow_disarm_wmi",
            "ath12k_mac_wait_tx_complete",
            "ath12k_wmi_wow_enable",
            "ath12k_wmi_wow_host_wakeup_ind",
            "ath12k_wmi_sta_keepalive",
            "ath12k_wmi_arp_ns_offload",
            "WMI_TLV_SERVICE_WOW",
        ):
            self.assertIn(sym, wow_bridge)

        runtime_cpp = (ROOT / "package/PadWifiRuntime.cpp").read_text()
        self.assertIn("volatile int32_t gWowMode = kOpdWifiWowModePowerDown;", runtime_cpp)
        self.assertIn("volatile uint64_t gWowSelftestReq = 0;", runtime_cpp)
        self.assertIn("const uint32_t stGen = static_cast<uint32_t>(stReq >> 32);", runtime_cpp)
        self.assertIn("suspendVetoed = false;", runtime_cpp)
        self.assertIn("bool restoreOnRollback,", runtime_cpp)
        self.assertIn('PE_parse_boot_argn("opd2404-wifi-wow"', runtime_cpp)
        self.assertIn("captureWowProbe1();", runtime_cpp)
        self.assertIn("opd2404_wifi_choose_sleep_action(", runtime_cpp)
        self.assertIn("opd2404_wifi_wow_suspend(", runtime_cpp)
        self.assertIn("opd2404_wifi_wow_resume(", runtime_cpp)
        self.assertIn("msiArmForWowWake()", runtime_cpp)
        self.assertIn("opd2404_sleep_request_wifi_wake()", runtime_cpp)
        self.assertIn("opd2404_wifi_wow_wake_triggered(", runtime_cpp)
        self.assertIn("opd2404_wifi_wow_note_gpio96_wake(", runtime_cpp)
        self.assertIn("opd2404_wifi_wow_kick_worker(", runtime_cpp)
        self.assertIn("msiWowReady()", runtime_cpp)
        self.assertIn("coldTeardownAfterKeepLink(", runtime_cpp)
        self.assertIn("opd2404_wifi_wow_isolate_ep()", runtime_cpp)
        self.assertIn("bool keptLinkActive = false;", runtime_cpp)
        self.assertIn("memcpy(st.ipv4, gObservedIpv4, sizeof(st.ipv4));", runtime_cpp)

        power_inc = (ROOT / "package/PadWifiPower.inc").read_text()
        self.assertIn("get_preemption_level() != 0", power_inc)
        for fn in (
            "opd2404_wifi_wow_probe_pcie",
            "opd2404_wifi_keeplink_suspend_hw",
            "opd2404_wifi_keeplink_resume_hw",
            "opd2404_wifi_keeplink_ensure_d0_hw",
            "opd2404_wifi_wow_gpio96_is_high",
        ):
            self.assertIn(fn, power_inc)

        ks_c = (ROOT / "package/KernelSupport.c").read_text()
        self.assertIn("opd2404_wifi_wow,", ks_c)
        self.assertIn("opd2404_wifi_wow_probe,", ks_c)
        self.assertIn("proc_suser(current_proc()) != 0", ks_c)


if __name__ == "__main__":
    unittest.main()
