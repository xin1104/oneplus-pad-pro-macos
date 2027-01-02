# SPDX-License-Identifier: BSD-2-Clause-Patent
"""macOS 原生 Wi-Fi 顶栏菜单协议栈、PCIe0 睡眠优雅下电唤醒重连与钥匙串同步主机测试。"""

import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock

from installer import assemble, macos_seed, tablet_setup, wizard_controller as wizard
from scripts import build_pad_boot_switch as switch, build_pad_companion as companion
from scripts import build_pad_osk as osk, build_pad_wifi_service as wifi_svc
from scripts import pad_install, stage_pad_dualmode as stage
from tests.synthetic_fixtures import make_supplicant
from tests.test_osk_and_bare_tablet_seed import signed_package as _make_signed_package
from tools import build_installer_img as image

ROOT = Path(__file__).resolve().parents[1]
CC = next((shutil.which(name) for name in ("gcc", "clang", "cc") if shutil.which(name)), None)
CFLAGS = ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror"]


HOST_C_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "package/PadWifiApple80211.h"
#include "package/PadWifiSleep.h"
#include "userland/wifi-service/DesktopGate.h"
#include "userland/wifi-service/WifiProfile.h"

struct mmio_op {
    int kind; /* 1=write, 2=sleep */
    int space;
    uint32_t offset;
    uint32_t value;
};

struct mock_hw {
    uint32_t cfg[16];
    uint32_t dbi[0x240];
    uint32_t parf[0x100];
    uint32_t gcc[0x1c000];
    uint32_t ref[0x80];
    uint32_t wlan_en[8];
    uint32_t perst[8];
    uint32_t bt_en_touches;
    bool stick_ltssm_l0;
    bool strict_clock_gate;
    bool block_cfg_gdsc_done;
    struct mmio_op log[160];
    unsigned log_count;
};

static uint32_t mock_read32(void *raw, int space, uint32_t off)
{
    struct mock_hw *hw = (struct mock_hw *)raw;
    const uint32_t idx = off / 4u;
    switch (space) {
    case kOpdWifiMmioCfg:
        if (hw->strict_clock_gate) {
            assert((hw->gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] & OPD2404_WIFI_GCC_VOTE8_MASK) == OPD2404_WIFI_GCC_VOTE8_MASK);
        }
        return idx < 16 ? hw->cfg[idx] : 0xffffffffu;
    case kOpdWifiMmioDbi:
        if (hw->strict_clock_gate) {
            assert((hw->gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] & OPD2404_WIFI_GCC_VOTE8_MASK) == OPD2404_WIFI_GCC_VOTE8_MASK);
        }
        return idx < 0x240 ? hw->dbi[idx] : 0xffffffffu;
    case kOpdWifiMmioParf:
        if (hw->strict_clock_gate) {
            assert((hw->gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] & OPD2404_WIFI_GCC_VOTE8_MASK) == OPD2404_WIFI_GCC_VOTE8_MASK);
        }
        return idx < 0x100 ? hw->parf[idx] : 0xffffffffu;
    case kOpdWifiMmioGcc:    return idx < 0x1c000 ? hw->gcc[idx] : 0xffffffffu;
    case kOpdWifiMmioRef:    return idx < 0x80 ? hw->ref[idx] : 0xffffffffu;
    case kOpdWifiMmioWlanEn: return idx < 8 ? hw->wlan_en[idx] : 0xffffffffu;
    case kOpdWifiMmioPerst:  return idx < 8 ? hw->perst[idx] : 0xffffffffu;
    default: return 0xffffffffu;
    }
}

static void mock_write32(void *raw, int space, uint32_t off, uint32_t val)
{
    struct mock_hw *hw = (struct mock_hw *)raw;
    const uint32_t idx = off / 4u;
    assert(hw->log_count < 160);
    hw->log[hw->log_count++] = (struct mmio_op){ 1, space, off, val };
    switch (space) {
    case kOpdWifiMmioCfg:    assert(idx < 16); hw->cfg[idx] = val; break;
    case kOpdWifiMmioDbi:
        assert(idx < 0x240);
        hw->dbi[idx] = val;
        break;
    case kOpdWifiMmioParf:
        assert(idx < 0x100);
        hw->parf[idx] = val;
        if (!hw->stick_ltssm_l0 && off == OPD2404_WIFI_PARF_LTSSM_OFF && !(val & OPD2404_WIFI_PARF_LTSSM_EN)) {
            hw->dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x00u;
        }
        break;
    case kOpdWifiMmioGcc:
        assert(idx < 0x1c000);
        hw->gcc[idx] = val;
        if (off == OPD2404_WIFI_GCC_GDSC_VOTE_OFF ||
            off == OPD2404_WIFI_GCC_PCIE0_GDSC_OFF ||
            off == OPD2404_WIFI_GCC_PHY_GDSC_OFF) {
            const uint32_t v = hw->gcc[OPD2404_WIFI_GCC_GDSC_VOTE_OFF / 4u];
            if ((v & (1u << 0)) && (hw->gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] & 1u)) {
                hw->gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] &= ~(1u << 31);
                if (!hw->block_cfg_gdsc_done)
                    hw->gcc[OPD2404_WIFI_GCC_PCIE0_CFG_GDSC / 4u] |= (1u << 15);
            }
            if ((v & (1u << 3)) && (hw->gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] & 1u)) {
                hw->gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] &= ~(1u << 31);
                if (!hw->block_cfg_gdsc_done)
                    hw->gcc[OPD2404_WIFI_GCC_PHY_CFG_GDSC / 4u] |= (1u << 15);
            }
        }
        break;
    case kOpdWifiMmioRef:    assert(idx < 0x80); hw->ref[idx] = val; break;
    case kOpdWifiMmioWlanEn: assert(idx < 8); hw->wlan_en[idx] = val; break;
    case kOpdWifiMmioPerst:  assert(idx < 8); hw->perst[idx] = val; break;
    default: assert(0 && "unexpected MMIO space");
    }
}

static void mock_sleep_ms(void *raw, uint32_t ms)
{
    struct mock_hw *hw = (struct mock_hw *)raw;
    assert(hw->log_count < 160);
    hw->log[hw->log_count++] = (struct mmio_op){ 2, -1, 0u, ms };
}

static int bit_is_set(const uint8_t *bm, unsigned bit)
{
    return (bm[bit / 8u] & (1u << (bit % 8u))) != 0;
}

static void test_apple80211_protocol(void)
{
    uint8_t caps[OPD2404_WIFI_CAPS_BYTES];
    assert(OPD2404_WIFI_CAPS_BYTES == 23u);
    opd2404_wifi_caps_fill(caps);
    const unsigned expected[] = { 1, 2, 3, 6, 9, 10, 13, 14, 17, 19, 20, 22, 29, 46, 48, 49, 75, 76 };
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        assert(bit_is_set(caps, expected[i]));
    }
    assert(!bit_is_set(caps, 33));
    assert(!bit_is_set(caps, 73));
    assert(!bit_is_set(caps, 32) && !bit_is_set(caps, 72));
    opd2404_wifi_caps_fill_awdl(caps, true);
    assert(bit_is_set(caps, 32) && !bit_is_set(caps, 72));
    assert(!bit_is_set(caps, 96));

    struct opd2404_wifi_driver_availability avail;
    opd2404_wifi_fill_driver_available(&avail, true, 0u);
    assert(sizeof(avail) == 0xf8u);
    assert(avail.version == 1u && avail.flags == 0u && avail.available == 1u);
    opd2404_wifi_fill_driver_available(&avail, false, 7u);
    assert(avail.available == 0u && avail.reason == 7u);

    uint8_t scalar[8];
    uint32_t out_len = 0, v32 = 0;
    opd2404_wifi_pack_scalar_get(4u, 866u, scalar, &out_len);
    assert(out_len == 4u);
    memcpy(&v32, scalar, 4u);
    assert(v32 == 866u);
    opd2404_wifi_pack_scalar_get(8u, 866u, scalar, &out_len);
    assert(out_len == 8u);
    uint32_t pair[2];
    memcpy(pair, scalar, 8u);
    assert(pair[0] == 1u && pair[1] == 866u);

    char cc[3];
    const uint8_t wire_cn[8] = { 1, 0, 0, 0, 'C', 'N', 0, 0 };
    assert(opd2404_wifi_parse_country_set(wire_cn, 8u, cc) == 0);
    assert(strcmp(cc, "CN") == 0);
    const uint8_t bad_ver[8] = { 0, 0, 0, 0, 'U', 'S', 0, 0 };
    assert(opd2404_wifi_parse_country_set(bad_ver, 8u, cc) == EINVAL);
    const uint8_t bad_low[8] = { 1, 0, 0, 0, 'c', 'n', 0, 0 };
    assert(opd2404_wifi_parse_country_set(bad_low, 8u, cc) == EINVAL);

    uint32_t resolved = 0, plen = 0;
    char pass[65];
    assert(opd2404_wifi_validate_associate(1u, 0u, 5u, 0u, 0u, NULL, &resolved, pass, &plen) == 0);
    assert(resolved == 0u && plen == 0u);

    const uint8_t wpa2_pw[] = "onepluspadpro";
    assert(opd2404_wifi_validate_associate(1u, 0x08u, 6u, 13u, 10u, wpa2_pw, &resolved, pass, &plen) == 0);
    assert(resolved == 0x08u && plen == 13u && strcmp(pass, "onepluspadpro") == 0);

    uint8_t pmk32[32];
    for (unsigned i = 0; i < 32u; ++i) pmk32[i] = (uint8_t)(0xa0u + (i & 0x0fu));
    assert(opd2404_wifi_validate_associate(1u, 0x0400u, 6u, 32u, 6u, pmk32, &resolved, pass, &plen) == 0);
    assert(resolved == 0x0400u && plen == 64u && strncmp(pass, "a0a1a2a3", 8) == 0);

    uint8_t sae64[64];
    memset(sae64, 'a', sizeof(sae64));
    assert(opd2404_wifi_validate_associate(1u, 0x1000u, 6u, 64u, 10u, sae64, &resolved, pass, &plen) == EINVAL);
    memset(sae64, 'S', sizeof(sae64));
    assert(opd2404_wifi_validate_associate(1u, 0x08u, 6u, 64u, 10u, sae64, &resolved, pass, &plen) == EINVAL);
    assert(opd2404_wifi_validate_associate(1u, 0x1000u, 6u, 64u, 10u, sae64, &resolved, pass, &plen) == 0);
    assert(resolved == 0x0040u && plen == 64u && pass[63] == 'S' && pass[64] == '\0');

    /* Bounded desktop power gate + redundant POWER=1 guard */
    bool unlocked = false;
    assert(!opd2404_wifi_should_apply_power_set_timed(true, false, false, 10000ULL, &unlocked) && !unlocked);
    assert(opd2404_wifi_should_apply_power_set_timed(true, false, false, OPD2404_WIFI_BOOT_GUARD_MS, &unlocked) && unlocked);
    assert(opd2404_wifi_should_apply_power_set(false, true, false));
    assert(opd2404_wifi_should_apply_power_set(true, false, true));
    assert(opd2404_wifi_is_redundant_power_on(true, true, 6u, 0u));
    assert(!opd2404_wifi_is_redundant_power_on(true, true, 0u, 0u));
    assert(!opd2404_wifi_is_redundant_power_on(false, true, 0u, 0u));

    /* Unified channel table consistency across CHANNELS_INFO (207) and SUPPORTED_CHANNELS (27/254) */
    static uint8_t chinfo[OPD2404_WIFI_CHANNELS_INFO_BYTES];
    struct opd2404_wifi_chan_record list[32];
    const uint16_t freqs[] = { 2412, 5180, 5260, 5825 };
    const uint8_t widths[] = { 8, 3 | 16, 1 | 4, 0 };
    assert(opd2404_wifi_fill_channels_info(chinfo, sizeof(chinfo), freqs, 4u, widths) == 0x2720u);
    const uint32_t list_n = opd2404_wifi_fill_supported_channels(list, 32u, freqs, 4u, widths);
    /* ch1: 20MHz (1), ch36: 20/40/80 (3), ch52: 20/40 (2), ch165: 20MHz ONLY (1) => 7 entries */
    assert(list_n == 7u);
    assert(chinfo[OPD2404_WIFI_CHINFO_PASSIVE_AT] && !chinfo[OPD2404_WIFI_CHINFO_DFS_AT]);
    assert(chinfo[OPD2404_WIFI_CHINFO_INDOOR_AT + 1] && !chinfo[OPD2404_WIFI_CHINFO_PASSIVE_AT + 1]);
    assert(chinfo[OPD2404_WIFI_CHINFO_PASSIVE_AT + 2] && chinfo[OPD2404_WIFI_CHINFO_DFS_AT + 2]);
    assert(!(list[0].flags & 0x80u) && (list[1].flags & 0x80u) && !(list[4].flags & 0x80u));
    assert(chinfo[OPD2404_WIFI_CHINFO_BW40_AT + 2] == 1u && chinfo[OPD2404_WIFI_CHINFO_BW80_AT + 2] == 0u);
    assert(chinfo[OPD2404_WIFI_CHINFO_BW40_AT + 1] == 1u && chinfo[OPD2404_WIFI_CHINFO_BW80_AT + 1] == 1u);
    assert(chinfo[OPD2404_WIFI_CHINFO_BW40_AT + 3] == 0u && chinfo[OPD2404_WIFI_CHINFO_BW80_AT + 3] == 0u);
    unsigned ch165_count = 0;
    for (uint32_t i = 0; i < list_n; ++i) {
        if (list[i].channel == 165u) {
            ++ch165_count;
            assert((list[i].flags & (0x2u | 0x4u | 0x400u)) == 0x2u); /* strictly 20 MHz */
        }
    }
    assert(ch165_count == 1u);

    assert(opd2404_wifi_link_quality(false, -50) == -2);
    assert(opd2404_wifi_link_quality(true, -65) == 100);
    assert(opd2404_wifi_link_quality(true, -79) == 50);
    assert(opd2404_wifi_link_quality(true, -88) == 20);
    assert(opd2404_wifi_gi_ns(0u) == 800u && opd2404_wifi_gi_ns(1u) == 1600u && opd2404_wifi_gi_ns(2u) == 3200u);
}

static void test_pcie_suspend_and_pending_vs_verified_sessions(void)
{
    static struct mock_hw hw;
    memset(&hw, 0, sizeof(hw));
    hw.cfg[0] = 0x110717cbu;
    hw.cfg[1] = 0x0006u;
    hw.dbi[1] = 0x0006u;
    hw.dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x11u;
    hw.dbi[OPD2404_WIFI_DBI_MSI_EN_OFF / 4u] = 0xffffffffu;
    hw.parf[OPD2404_WIFI_PARF_LTSSM_OFF / 4u] = OPD2404_WIFI_PARF_LTSSM_EN;
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = (1u << 31);
    hw.gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] = (1u << 31);
    const uint32_t unrelated_gdsc_vote = (1u << 1) | (1u << 5);
    hw.gcc[OPD2404_WIFI_GCC_GDSC_VOTE_OFF / 4u] = unrelated_gdsc_vote;
    hw.strict_clock_gate = true;
    const uint32_t unrelated_vote8 = 0x5500u;
    const uint32_t unrelated_vote0 = (1u << 3) | (1u << 9) | (1u << 28);
    hw.gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] = unrelated_vote8 | OPD2404_WIFI_GCC_VOTE8_MASK;
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = unrelated_vote0 | OPD2404_WIFI_GCC_VOTE0_MASK;
    hw.ref[OPD2404_WIFI_TCSR_CLKREF_OFF / 4u] = 1u;
    hw.wlan_en[1] = OPD2404_WIFI_GPIO_OUT_HIGH;
    hw.perst[1] = OPD2404_WIFI_GPIO_OUT_HIGH;

    const struct opd2404_wifi_pci_hw_ops ops = { mock_read32, mock_write32, mock_sleep_ms };
    assert(opd2404_wifi_pci_suspend_sequence(&ops, &hw, true));

    assert((hw.cfg[1] & 7u) == 0u);
    assert((hw.dbi[1] & 7u) == 0u);
    assert(hw.dbi[OPD2404_WIFI_DBI_MSI_EN_OFF / 4u] == 0u);
    assert(hw.dbi[OPD2404_WIFI_DBI_MSI_MASK_OFF / 4u] == 0xffffffffu);
    assert((hw.parf[OPD2404_WIFI_PARF_LTSSM_OFF / 4u] & OPD2404_WIFI_PARF_LTSSM_EN) == 0u);
    assert((hw.parf[OPD2404_WIFI_PARF_PHY_CTRL_OFF / 4u] & 1u) == 1u);
    assert((hw.perst[1] & OPD2404_WIFI_GPIO_OUT_HIGH) == 0u);
    assert((hw.wlan_en[1] & OPD2404_WIFI_GPIO_OUT_HIGH) == 0u);
    assert(hw.bt_en_touches == 0u);
    assert((hw.gcc[OPD2404_WIFI_GCC_PIPE_MUX_OFF / 4u] & 3u) == OPD2404_WIFI_PIPE_MUX_XO);
    assert(hw.gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] == unrelated_vote8);
    assert(hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] == unrelated_vote0);
    assert((hw.ref[OPD2404_WIFI_TCSR_CLKREF_OFF / 4u] & 1u) == 0u);
    assert((hw.gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] & 1u) == 1u);
    assert((hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] & 1u) == 1u);
    assert(hw.gcc[OPD2404_WIFI_GCC_GDSC_VOTE_OFF / 4u] == (unrelated_gdsc_vote | OPD2404_WIFI_GCC_GDSC_VOTE_MASK));

    int idx_ltssm = -1, idx_perst = -1, idx_delay = -1, idx_wlan = -1, idx_gdsc = -1;
    for (unsigned i = 0; i < hw.log_count; ++i) {
        const struct mmio_op *op = &hw.log[i];
        if (op->kind == 1 && op->space == kOpdWifiMmioParf && op->offset == OPD2404_WIFI_PARF_LTSSM_OFF) idx_ltssm = (int)i;
        if (op->kind == 1 && op->space == kOpdWifiMmioPerst && op->offset == OPD2404_WIFI_GPIO_IO_OFF) idx_perst = (int)i;
        if (op->kind == 2 && op->value >= 2u && idx_perst >= 0 && idx_wlan < 0) idx_delay = (int)i;
        if (op->kind == 1 && op->space == kOpdWifiMmioWlanEn && op->offset == OPD2404_WIFI_GPIO_IO_OFF) idx_wlan = (int)i;
        if (op->kind == 1 && op->space == kOpdWifiMmioGcc && op->offset == OPD2404_WIFI_GCC_PCIE0_GDSC_OFF) idx_gdsc = (int)i;
    }
    assert(idx_ltssm >= 0 && idx_perst > idx_ltssm && idx_delay > idx_perst &&
           idx_wlan > idx_delay && idx_gdsc > idx_wlan);

    /* Re-entry after clocks are already gated (even if Core PWR_ON is still latched): NEVER touch CFG/DBI/PARF */
    hw.log_count = 0;
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = (1u << 31);
    hw.gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] = unrelated_vote8;
    assert(opd2404_wifi_pci_suspend_sequence(&ops, &hw, false));
    for (unsigned i = 0; i < hw.log_count; ++i) {
        assert(hw.log[i].space != kOpdWifiMmioCfg &&
               hw.log[i].space != kOpdWifiMmioDbi &&
               hw.log[i].space != kOpdWifiMmioParf);
    }

    /* Fault reporting: if LTSSM fails to exit L0, suspend reports false while still pulling pins low */
    memset(&hw, 0, sizeof(hw));
    hw.stick_ltssm_l0 = true;
    hw.dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x11u;
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = (1u << 31);
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = OPD2404_WIFI_GCC_VOTE0_MASK;
    hw.gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] = OPD2404_WIFI_GCC_VOTE8_MASK;
    hw.wlan_en[1] = OPD2404_WIFI_GPIO_OUT_HIGH;
    hw.perst[1] = OPD2404_WIFI_GPIO_OUT_HIGH;
    assert(!opd2404_wifi_pci_suspend_sequence(&ops, &hw, false));
    assert((hw.perst[1] & OPD2404_WIFI_GPIO_OUT_HIGH) == 0u);
    assert((hw.wlan_en[1] & OPD2404_WIFI_GPIO_OUT_HIGH) == 0u);
    assert((hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] & 1u) == 1u);

    /* Link-Down safety: when endpoint_reachable=true but live DBI LTSSM != L0, NEVER touch kOpdWifiMmioCfg */
    memset(&hw, 0, sizeof(hw));
    hw.cfg[0] = 0x110717cbu;
    hw.dbi[OPD2404_WIFI_DBI_PORT_DEBUG0_OFF / 4u] = 0x00u;
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = (1u << 31);
    hw.gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] = (1u << 31);
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = OPD2404_WIFI_GCC_VOTE0_MASK;
    hw.gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] = OPD2404_WIFI_GCC_VOTE8_MASK;
    hw.wlan_en[1] = OPD2404_WIFI_GPIO_OUT_HIGH;
    hw.perst[1] = OPD2404_WIFI_GPIO_OUT_HIGH;
    assert(!opd2404_wifi_pci_suspend_sequence(&ops, &hw, true));
    assert((hw.perst[1] & OPD2404_WIFI_GPIO_OUT_HIGH) == 0u);
    assert((hw.wlan_en[1] & OPD2404_WIFI_GPIO_OUT_HIGH) == 0u);
    assert((hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] & 1u) == 1u);
    for (unsigned i = 0; i < hw.log_count; ++i) {
        assert(hw.log[i].space != kOpdWifiMmioCfg);
    }

    /* Missing VOTE0 (NoC interconnect clocks) must also block CFG/DBI/PARF MMIO */
    memset(&hw, 0, sizeof(hw));
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = (1u << 31);
    hw.gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] = (1u << 31);
    hw.gcc[OPD2404_WIFI_GCC_VOTE8_OFF / 4u] = OPD2404_WIFI_GCC_VOTE8_MASK;
    hw.gcc[OPD2404_WIFI_GCC_VOTE0_OFF / 4u] = 0u;
    assert(!opd2404_wifi_pcie_mmio_ready(&ops, &hw));
    assert(opd2404_wifi_pci_suspend_sequence(&ops, &hw, false));
    for (unsigned i = 0; i < hw.log_count; ++i) {
        assert(hw.log[i].space != kOpdWifiMmioCfg &&
               hw.log[i].space != kOpdWifiMmioDbi &&
               hw.log[i].space != kOpdWifiMmioParf);
    }

    /* POLL_CFG_GDSCR contract: PWR_ON==0 without CFG bit 15 (or CFG==0xffffffff) must NOT confirm collapse */
    memset(&hw, 0, sizeof(hw));
    hw.block_cfg_gdsc_done = true;
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_GDSC_OFF / 4u] = 1u; /* PWR_ON=0, SW_COLLAPSE=1 */
    hw.gcc[OPD2404_WIFI_GCC_PHY_GDSC_OFF / 4u] = 1u;
    hw.gcc[OPD2404_WIFI_GCC_PCIE0_CFG_GDSC / 4u] = 0xffffffffu;
    hw.gcc[OPD2404_WIFI_GCC_PHY_CFG_GDSC / 4u] = 0u;
    assert(!opd2404_wifi_pci_suspend_sequence(&ops, &hw, false));

    /* Pending vs verified session semantics: A -> B fails => A stays preserved! */
    struct opd2404_wifi_saved_session verified, pending;
    memset(&verified, 0, sizeof(verified));
    memset(&pending, 0, sizeof(pending));
    const uint8_t bssid_a[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x01 };
    const uint8_t bssid_b[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x02 };

    opd2404_wifi_session_save(&pending, (const uint8_t *)"NetA", 4u, NULL, false, "passA_1234", 10u, 0x08u);
    assert(!verified.valid && pending.valid);
    opd2404_wifi_session_commit(&verified, &pending, bssid_a, true);
    assert(verified.valid && !pending.valid && verified.has_bssid && verified.bssid[5] == 0x01u);

    /* Attempt switch to NetB with wrong password or timeout: NetA MUST remain intact */
    opd2404_wifi_session_save(&pending, (const uint8_t *)"NetB", 4u, bssid_b, true, "wrongPassB", 10u, 0x1000u);
    opd2404_wifi_session_on_connect_fail(&verified, &pending, true);
    assert(!pending.valid);
    assert(verified.valid && verified.ssid_len == 4u && memcmp(verified.ssid, "NetA", 4u) == 0);

    /* Same SSID with another credential or AKM is a different attempt. */
    opd2404_wifi_session_save(&pending, (const uint8_t *)"NetA", 4u, bssid_a, true, "wrongPassA", 10u, 0x08u);
    opd2404_wifi_session_on_connect_fail(&verified, &pending, true);
    assert(verified.valid && !pending.valid);
    opd2404_wifi_session_save(&pending, (const uint8_t *)"NetA", 4u, bssid_a, true, "passA_1234", 10u, 0x1000u);
    opd2404_wifi_session_on_connect_fail(&verified, &pending, true);
    assert(verified.valid && !pending.valid);

    /* If NetA itself later fails with BAD_KEY (router password changed), verified is wiped */
    opd2404_wifi_session_save(&pending, (const uint8_t *)"NetA", 4u, bssid_a, true, "passA_1234", 10u, 0x08u);
    opd2404_wifi_session_on_connect_fail(&verified, &pending, true);
    assert(!verified.valid && !pending.valid);
    for (size_t i = 0; i < sizeof(verified); ++i) assert(((const uint8_t *)&verified)[i] == 0u);
}

static void test_userland_gate_pid_count_and_profile(void)
{
    /* proc_listallpids returns PID count directly, never byte count */
    assert(opd2404_wifi_clamp_pid_count(-1, 256) == 0);
    assert(opd2404_wifi_clamp_pid_count(0, 256) == 0);
    assert(opd2404_wifi_clamp_pid_count(148, 256) == 148);
    assert(opd2404_wifi_clamp_pid_count(300, 256) == 256);

    struct opd2404_wifi_desktop_gate g = { 0u, 0u };
    for (int i = 0; i < 10; ++i) assert(!opd2404_wifi_desktop_ready(&g, 0u, 0, 1, 1));
    for (int i = 0; i < 10; ++i) assert(!opd2404_wifi_desktop_ready(&g, 501u, 1, 0, 1));
    for (int i = 0; i < 10; ++i) assert(!opd2404_wifi_desktop_ready(&g, 501u, 1, 1, 0));
    assert(!opd2404_wifi_desktop_ready(&g, 501u, 1, 1, 1));
    assert(!opd2404_wifi_desktop_ready(&g, 501u, 1, 1, 1));
    assert(opd2404_wifi_desktop_ready(&g, 501u, 1, 1, 1));
    assert(!opd2404_wifi_desktop_ready(&g, 502u, 1, 1, 1));

    assert(!opd2404_wifi_desktop_gate_timed_out(9u, 15u));
    assert(opd2404_wifi_desktop_gate_timed_out(OPD2404_WIFI_GATE_DESKTOP_MAX_TICKS, 10u));
    assert(opd2404_wifi_desktop_gate_timed_out(0u, OPD2404_WIFI_GATE_TOTAL_MAX_TICKS));

    struct opd2404_wifi_profile p;
    const char *txt_sae = "ssid=OnePlus Pad 5G\nsecurity=wpa3-sae\npsk=key=with=equals!2026\nbssid=02:aa:bb:cc:dd:ee\n";
    assert(opd2404_wifi_profile_parse((const uint8_t *)txt_sae, (uint32_t)strlen(txt_sae), &p) == NULL);
    assert(p.security == Opd2404WifiSecSae && p.ssid_len == 14u && p.psk_len == 20u);
    assert((p.flags & Opd2404WifiProfileHasBssid) && p.bssid[5] == 0xeeu);

    const char *no_nl = "ssid=PartialWrite\nsecurity=open";
    assert(opd2404_wifi_profile_parse((const uint8_t *)no_nl, (uint32_t)strlen(no_nl), &p) != NULL);
    for (size_t i = 0; i < sizeof(p); ++i) assert(((const uint8_t *)&p)[i] == 0u);
}

int main(void)
{
    test_apple80211_protocol();
    test_pcie_suspend_and_pending_vs_verified_sessions();
    test_userland_gate_pid_count_and_profile();
    puts("native_wifi_menu_and_sleep_c: OK");
    return 0;
}
"""


class NativeWifiMenuAndSleepTests(unittest.TestCase):
    @unittest.skipUnless(CC, "需要 C11 编译器")
    def test_c_protocol_pcie_sleep_and_profile_headers(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "harness.c"
            exe = Path(tmp) / ("harness.exe" if os.name == "nt" else "harness")
            src.write_text(HOST_C_HARNESS, encoding="utf-8")
            subprocess.run([CC, *CFLAGS, "-I" + str(ROOT), str(src), "-o", str(exe)], check=True)
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("native_wifi_menu_and_sleep_c: OK", out)

    def test_patches_board_power_and_ath12k_invariants(self):
        sheng_patch = (ROOT / "patches/wifi/ShengEthernet.patch").read_text(encoding="utf-8")
        wifi_patch = (ROOT / "patches/wifi/WifiNet.patch").read_text(encoding="utf-8")
        ath12k_py = (ROOT / "scripts/build_pad_ath12k.py").read_text(encoding="utf-8")
        boot_trace_inc = (ROOT / "package/PadUfsBootTrace.inc").read_text(encoding="utf-8")
        display_py = (ROOT / "scripts/build_pad_display.py").read_text(encoding="utf-8")
        wifi_svc_m = (ROOT / "userland/wifi-service/pad-wifi-service.m").read_text(encoding="utf-8")

        # P0-2: Formal install path without PADBTINI / opd2404-desktop-window=1 still starts Wi-Fi & ShengEthernet
        self.assertIn("padEnsureBoardDevicesStarted()", boot_trace_inc)
        self.assertGreaterEqual(boot_trace_inc.count("padEnsureBoardDevicesStarted();"), 5)
        self.assertIn('PE_get_default("opd2404-wifi-pcie"', sheng_patch)
        self.assertNotIn('\'"ethernet", &enabled\', \'"opd2404-desktop-window", &enabled\'', display_py)

        for daemon in ("airportd", "ControlCenter", "configd", "sharingd", "wifivelocityd", "wifip2pd", "wifianalyticsd"):
            self.assertIn(daemon, sheng_patch)
        self.assertIn("sheng_ethernet_wifi_link_quality", sheng_patch)

        for marker in (
            "OPD2404_WIFI_CAPS_BYTES",
            "kOpdWifiEvDriverAvailable",
            "opd2404_wifi_parse_country_set",
            "opd2404_wifi_validate_associate",
            "opd2404_wifi_fill_channels_info",
            "opd2404_wifi_fill_supported_channels",
            "opd2404_wifi_should_apply_power_set_timed",
            "opd2404_wifi_is_redundant_power_on",
            "opd2404_wifi_disconnect_settled",
            "opd2404_wifi_session_commit",
            "opd2404_wifi_session_on_connect_fail",
            "opd2404_wifi_net_set_online",
            "opd2404_wifi_net_will_sleep",
            "opd2404_wifi_net_did_wake",
            "opd2404_wifi_net_wake_reconnect_step",
            "opd2404_wifi_stall_result",
            "opd2404_wifi_radio_state",
            "opd2404_wifi_ipv4_observed",
            "complete_carrier(false)",
            "gUserOpSeq",
            "gPageOwner",
            "if (!sl) { memset(psk, 0, sizeof psk); thread_terminate(current_thread()); return; }",
        ):
            self.assertIn(marker, wifi_patch)

        self.assertIn("nw_mhi_pre_load", ath12k_py)
        self.assertIn("static int done; if (done) return; done = 1;", ath12k_py)
        self.assertIn("_opd2404_wifi_phy_gi", ath12k_py)
        self.assertIn("_opd2404_wifi_disconnect_settled", ath12k_py)
        self.assertIn("_opd2404_wifi_radio_state", ath12k_py)

        # P1-5 & P1-8: No duplicate sizeof(pid_t) division and one-shot profile shred
        self.assertIn("opd2404_wifi_clamp_pid_count", wifi_svc_m)
        self.assertNotIn("bytes / (int)sizeof(pid_t)", wifi_svc_m)
        self.assertIn("consume_and_shred_profile", wifi_svc_m)

    def test_ramdisk_overlay_self_contained_compose_with_all_userland_packages(self):
        # P0-1: Extract ONLY the files packed into installer.img /opt/caihong into an isolated
        # directory and run installer.assemble._compose in a clean subprocess without the host repo!
        overlay_bytes = image.build_overlay(ROOT)
        with tempfile.TemporaryDirectory() as tmp:
            isolated = Path(tmp) / "ramdisk_root"
            with Path(tmp, "ov.cpio").open("wb") as f:
                f.write(overlay_bytes)
            for name, (mode, _) in dict(image._members(overlay_bytes)).items():
                if not stat.S_ISREG(mode):
                    continue
                if not name.startswith("opt/caihong/") or name.endswith("PREBUILT-SHA256SUMS"):
                    continue
                for member_name, (m_mode, payload) in image._members(overlay_bytes, extract=name):
                    if member_name == name and stat.S_ISREG(m_mode) and isinstance(payload, (bytes, bytearray)):
                        dest = isolated / name
                        dest.parent.mkdir(parents=True, exist_ok=True)
                        dest.write_bytes(payload)
                        break

            stage_dir = Path(tmp) / "stage"
            (stage_dir / "userland/addon/bin").mkdir(parents=True)
            (stage_dir / "userland/addon/bin/coverd").write_bytes(b"coverd")
            cdhashes = [make_supplicant(stage_dir / "userland/addon")]
            for spec, pkg_name in (
                (switch, "boot-switch"),
                (companion, "pad-companion"),
                (osk, "pad-osk"),
                (wifi_svc, "wifi-service"),
            ):
                cdhashes.append(_make_signed_package(spec, stage_dir / "userland" / pkg_name))
            (stage_dir / "userland/cdhashes.json").write_text(json.dumps(cdhashes), encoding="utf-8")

            script = (
                "import struct, sys\n"
                "from pathlib import Path\n"
                "from unittest.mock import Mock\n"
                f"sys.path[:] = [{str(isolated / 'opt/caihong')!r}] + [p for p in sys.path if 'oneplus-pad-pro-macos' not in p]\n"
                "from installer import assemble\n"
                "base = struct.pack('<I16sI', 2, bytes(16), 0)\n"
                f"stage = Path({str(stage_dir)!r})\n"
                "assemble._compose(Mock(inputs=dict.fromkeys(assemble.TRUST, base), seed_settings={}, require_device_inputs=False, root_device=None, boot_device=None), stage)\n"
                "addon = (stage / 'addon.bin').read_bytes()\n"
                "assert b'bin/pad-wifi-service' in addon\n"
                "assert b'etc/wifi/install-id' in addon\n"
                "assert b'Library/LaunchDaemons/org.opd2404.airportd-kick.plist' in addon\n"
                "assert b'Library/LaunchDaemons/org.opd2404.wifi-controls.plist' in addon\n"
                "assert b'Library/LaunchDaemons/org.opd2404.wifi-join.plist' in addon\n"
                "print('ISOLATED_RAMDISK_COMPOSE_OK')\n"
            )
            env = dict(os.environ)
            env.pop("PYTHONPATH", None)
            out = subprocess.check_output([sys.executable, "-c", script], text=True, env=env)
            self.assertIn("ISOLATED_RAMDISK_COMPOSE_OK", out)

    def test_macos_seed_wifi_profile_is_strictly_opt_in_and_mode_protected(self):
        default_entries = {path: (blob, mode, uid, gid) for path, blob, mode, uid, gid in macos_seed.generate_seed_entries({})}
        self.assertNotIn(macos_seed.WIFI_PROFILE, default_entries)

        entries = {
            path: (blob, mode, uid, gid)
            for path, blob, mode, uid, gid in macos_seed.generate_seed_entries({
                "wifi_ssid": "PadStudio_5G",
                "wifi_psk": "MyStrongPassphrase2026!",
                "wifi_security": "wpa3-sae",
            })
        }
        self.assertIn(macos_seed.WIFI_PROFILE, entries)
        token, mode, uid, gid = entries[macos_seed.WIFI_PROFILE_DIR + "/install-id"]
        self.assertRegex(token, rb"^[a-f0-9]{32}\n$")
        self.assertEqual((mode, uid, gid), (0o600, 0, 0))
        blob, mode, uid, gid = entries[macos_seed.WIFI_PROFILE]
        self.assertEqual((mode, uid, gid), (0o600, 0, 0))
        self.assertEqual(blob, b"ssid=PadStudio_5G\nsecurity=wpa3-sae\npsk=MyStrongPassphrase2026!\n")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / macos_seed.WIFI_PROFILE
            home = root / "Users/pad"
            macos_seed._make_parents(root, target, home, ownership=False)
            self.assertTrue((root / macos_seed.WIFI_PROFILE_DIR).is_dir())
            if os.name == "posix":
                dir_mode = (root / macos_seed.WIFI_PROFILE_DIR).stat().st_mode & 0o777
                self.assertEqual(dir_mode, 0o700)

        with self.assertRaises(ValueError):
            macos_seed.normalize_settings({"wifi_ssid": "", "wifi_psk": "orphan_password"})
        with self.assertRaises(ValueError):
            macos_seed.normalize_settings({"wifi_ssid": "BadOpen", "wifi_psk": "12345678", "wifi_security": "open"})

    def test_wizard_wpa3_sae_detection_and_seed_preservation(self):
        # P2-2: Wizard scan detects WPA3-SAE APs (including 64-byte SAE passwords) and preserves security=wpa3-sae
        sae_scan = """BSS 11:22:33:44:55:66(on wlan0)
    signal: -48.0 dBm
    SSID: Studio_WPA3
    RSN:     * Version: 1
             * Group cipher: CCMP
             * Pairwise ciphers: CCMP
             * Authentication suites: SAE
             * Capabilities: MFP-required (0x0040)
BSS 11:22:33:44:55:77(on wlan0)
    signal: -55.0 dBm
    SSID: Legacy_WPA2
    RSN:     * Version: 1
             * Authentication suites: PSK
"""
        parsed = wizard.parse_scan(sae_scan)
        self.assertEqual(parsed[0], dict(ssid="Studio_WPA3", signal=100, secure=1, security="wpa3-sae"))
        self.assertEqual(parsed[1], dict(ssid="Legacy_WPA2", signal=90, secure=1, security="wpa2-psk"))
        same_name = wizard.parse_scan(sae_scan.replace("Legacy_WPA2", "Studio_WPA3"))
        self.assertEqual([(item["security"], item["signal"]) for item in same_name],
                         [("wpa3-sae", 100), ("wpa2-psk", 90)])

        sae_pw_64 = "S" * 64
        cfg = tablet_setup.wifi_config("Studio_WPA3", sae_pw_64, security="wpa3-sae").decode("utf-8")
        self.assertIn("key_mgmt=SAE", cfg)
        self.assertIn("sae_password=" + sae_pw_64.encode().hex(), cfg)
        special = '中文"password\\123'
        config = tablet_setup.wifi_config("Lab", special, security="wpa3-sae").decode()
        self.assertIn("sae_password=" + special.encode().hex(), config)
        with self.assertRaises(ValueError):
            tablet_setup.wifi_config("Lab", "a" * 64, security="wpa3-sae")

        with tempfile.TemporaryDirectory() as tmp:
            run_dir = Path(tmp)
            calls = []
            def fake_connect(ssid, psk=None, *, security=None):
                calls.append((ssid, psk, security))
                tablet_setup.wifi_config(ssid, psk, security=security)

            out = io.StringIO()
            ctrl = wizard.WizardController(
                out,
                device_info=lambda: dict(
                    model="OPD2404", ram_gib=16, total_sectors=256 * (1 << 30) // 4096,
                    serial="TEST123", layout="stock", battery_percent=90, unlocked=True, charging=False,
                ),
                probe=Mock(side_effect=wizard.f2fs_shrink.F2fsMetadataLockedError("locked")),
                runner=Mock(return_value=subprocess.CompletedProcess([], 0, stdout=sae_scan)),
                connect=fake_connect,
                proxy_check=lambda v: "",
                execute=Mock(),
                reboot=Mock(),
                beat=Mock(),
            )
            ctrl.handle({"event": "ready"})
            ctrl.handle({"event": "select_action", "action": "install"})
            ctrl.handle({"event": "set_storage", "keep_android": 0, "android_gib": 64})
            ctrl.handle({"event": "next_storage", "keep_android": 0, "android_gib": 64})
            ctrl.handle({"event": "join_wifi", "ssid": "Studio_WPA3", "psk": sae_pw_64})
            self.assertFalse((run_dir / "wifi-seed.profile").exists())
            self.assertEqual(ctrl.screen, "confirm")
            ctrl.apply()
            settings = ctrl.execute.call_args.args[0]
            self.assertEqual(settings["wifi_security"], "wpa3-sae")
            self.assertEqual(settings["wifi_psk"], sae_pw_64)

        args = pad_install.parser().parse_args([
            "bootstrap", "--wifi-ssid", "LabWiFi", "--wifi-psk", "sae_password_123",
            "--wifi-security", "wpa3-sae", "--dry-run",
        ])
        self.assertEqual((args.wifi_ssid, args.wifi_psk, args.wifi_security),
                         ("LabWiFi", "sae_password_123", "wpa3-sae"))

    def test_wifi_service_signed_staging_and_trustcache(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pkg = root / "userland/wifi-service"
            digest = _make_signed_package(wifi_svc, pkg)
            files, hashes = {}, []
            stage.stage_wifi_service_into_addon(files, hashes, pkg, required=True)
            self.assertEqual(hashes, [digest])
            self.assertEqual(files[wifi_svc.BINARY][0], 0o755)
            for plist_rel in wifi_svc.RESOURCES:
                self.assertEqual(files[plist_rel][0], 0o644)

            (root / "userland/cdhashes.json").write_text(json.dumps(hashes), encoding="utf-8")
            base = struct.pack("<I16sI", 2, bytes(16), 0)
            assemble._compose_components(dict.fromkeys(assemble.TRUST, base), root)
            cache = (root / "trustcache").read_bytes()
            count, _, _, _, offset = struct.unpack_from("<5I", cache)
            self.assertEqual(count, 4)
            self.assertEqual(cache[offset + 24 : offset + 44].hex(), digest)

            addon = (root / "addon.bin").read_bytes()
            magic, entry_count, _, total_len = struct.unpack_from("<8sIIQ", addon)
            self.assertEqual((magic, entry_count, total_len), (b"NGPUADD2", 5, len(addon)))

            (pkg / wifi_svc.BINARY).write_bytes(b"corrupted")
            with self.assertRaises(ValueError):
                stage.stage_wifi_service_into_addon({}, [], pkg, required=True)

    def test_msi_suspend_masks_spi_first_and_respects_clock_gate(self):
        runtime = (ROOT / "package/PadWifiRuntime.cpp").read_text(encoding="utf-8")
        drain_start = runtime.index("bool msiMaskAndDrainDbi(")
        drain_end = runtime.index("\n}\n", drain_start) + 3
        drain_fn = runtime[drain_start:drain_end]
        # SPI mask, gMsiMasked fence, and in-flight drain timeout check must precede any DBI write,
        # and DBI write must check clock gate.
        self.assertLess(drain_fn.index("gMsiMasked"), drain_fn.index("gMsiDbi[kMsiEnable0"))
        self.assertLess(drain_fn.index("armcpu_spi_mask"), drain_fn.index("gMsiDbi[kMsiEnable0"))
        self.assertLess(drain_fn.index("gMsiInFlight"), drain_fn.index("gMsiDbi[kMsiEnable0"))
        self.assertIn("opd2404_wifi_pcie_mmio_active", drain_fn)
        susp_start = runtime.index("bool msiSuspendAndMask()")
        susp_end = runtime.index("\n}\n", susp_start) + 3
        self.assertIn("msiMaskAndDrainDbi(", runtime[susp_start:susp_end])
        power = (ROOT / "package/PadWifiPower.inc").read_text(encoding="utf-8")
        self.assertIn('extern "C" bool opd2404_wifi_pcie_mmio_active(void)', power)


if __name__ == "__main__":
    unittest.main()
