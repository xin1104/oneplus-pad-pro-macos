#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build sheng's locked portable wireless module with caihong's Linux compiler."""
import os
from pathlib import Path
import shutil
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sheng = root / "sources/UniXNU-sheng"
module = sheng / "drivers/Ath12kWifi"
recipe = sheng / "scripts/build-ath12k-wifi.py"
output = root / "out/wifi-wcn7850/objects"
prefix = root / ".cache/pad-toolchain"
llvm = Path("/usr/lib/llvm-21/bin")
compiler = prefix / "CommandLineTools/usr/bin/clang"
if not (compiler.is_file() and all((llvm / name).is_file() for name in ("llvm-nm", "llvm-objcopy"))):
    raise SystemExit("Prepare caihong's Linux arm64e compiler and LLVM object tools")
def rev(repo, spec):
    return subprocess.check_output(["git", "-C", repo, "rev-parse", spec], text=True).strip()
if rev(module, "HEAD") != rev(sheng, "HEAD:drivers/Ath12kWifi"):
    raise SystemExit("Ath12kWifi does not match the sheng revision")
def replace_once(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise SystemExit(f"Review Ath12kWifi source anchor {anchor[:80]!r}")
    return source.replace(anchor, replacement, 1)


# Run the locked recipe's own input verification and staging before reading
# generated files. Do not build from copies left by a previous invocation.
source = recipe.read_text()
for step in ("fetch-sources", "prepare"):
    prepare = f"subprocess.run(['bash', str(module / 'tools/{step}.sh')], check=True, stdout=subprocess.DEVNULL)"
    source = replace_once(source, prepare, "")
    subprocess.run(["bash", str(module / f"tools/{step}.sh")], check=True, stdout=subprocess.DEVNULL)

runtime_path = Path("shim/src/lx_rt.c")
runtime_source = (module / runtime_path).read_text()
poll_limit = "return g_irq_polling && maximum > 1 ? 1 : maximum;"
if runtime_source.count(poll_limit) != 1:
    raise SystemExit("Review the Ath12kWifi polling deadline for OPD2404")
# PadWifiRuntime bounds each wait by association state and recent traffic.
# The shim has already shortened maximum for pending IRQs, work and both timer lists.
board_runtime = output / "opd2404" / runtime_path.name
board_runtime.parent.mkdir(parents=True, exist_ok=True)
board_runtime.write_text(runtime_source.replace(poll_limit, "return maximum;"))

# OPD2404 / WCN7850 single_pdev_only 5 GHz discovery fixes:
# 1. reg.c (ath12k_regd_update): ar->pdev->cap.band[] is indexed by NL80211_BAND_*
#    (0=2GHz, 1=5GHz), not WMI_HOST_WLAN_*_CAP (1, 2). Indexing with WMI_HOST_WLAN_5GHZ_CAP (2)
#    read uninitialized phy_id=0 (2 GHz reg_cap with low/high_5ghz_chan=0), leaving
#    ar->freq_range at 2.4 GHz only so ath12k_reg_update_chan_list omitted all 5 GHz channels.
#    Also allow 5 GHz range update even when supports_6ghz is true.
# 2. mac.c (ath12k_mac_setup_channels_rates): switch reg_cap to the 5 GHz phy_id before
#    testing reg_cap->high_5ghz_chan / low_5ghz_chan, instead of after those checks.
reg_path = Path("out/ath12k-src/reg.c")
reg_source = (module / reg_path).read_text()
old_reg_block = """\tif (supported_bands & WMI_HOST_WLAN_2GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_2GHZ_CAP].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_2ghz_chan, ab->reg_freq_2ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_2ghz_chan, ab->reg_freq_2ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && !ar->supports_6ghz) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_5GHZ_CAP].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && ar->supports_6ghz) {
\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}"""
new_reg_block = """\tif (supported_bands & WMI_HOST_WLAN_2GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[NL80211_BAND_2GHZ].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_2ghz_chan, ab->reg_freq_2ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_2ghz_chan, ab->reg_freq_2ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[NL80211_BAND_5GHZ].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tif (reg_cap->low_5ghz_chan < ATH12K_MIN_6GHZ_FREQ) {
\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);
\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);
\t\t\tif (freq_low <= freq_high)
\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t\t}

\t\tif (ar->supports_6ghz) {
\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);
\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);
\t\t\tif (freq_low <= freq_high)
\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t\t}
\t}"""
if reg_source.count(old_reg_block) != 1:
    raise SystemExit("Review ath12k reg.c 5 GHz freq_range block")
board_reg = output / "opd2404" / reg_path.name
# A driver hint alone is ignored on a SELF_MANAGED wiphy. A SET 51
# request is delivered by the worker as a user hint to ath12k_reg_notifier.
# Only a successful WMI_REG_CHAN_LIST_CC_EXT event updates the live regd.
reg_source = reg_source.replace(old_reg_block, new_reg_block)
reg_source = replace_once(reg_source, "\tif (!IS_ENABLED(CONFIG_ATH_REG_DYNAMIC_USER_REG_HINTS)) {",
                          "\tif (!ar->ab->hw_params->current_cc_support &&\n"
                          "\t    !IS_ENABLED(CONFIG_ATH_REG_DYNAMIC_USER_REG_HINTS)) {")
reg_source = replace_once(reg_source, "\t\t\tchannel = &bands[band]->channels[i];",
                          """\t\t\tchannel = &bands[band]->channels[i];
            /* Preserve disabled channels and any stricter firmware limits. */
            if ((channel->center_freq >= 5260 && channel->center_freq <= 5320) ||
                (channel->center_freq >= 5500 && channel->center_freq <= 5720))
                channel->flags |= IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR;""")
board_reg.write_text(reg_source)

mac_path = Path("out/ath12k-src/mac.c")
mac_source = (module / mac_path).read_text()
old_mac_5g_head = """\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (reg_cap->high_5ghz_chan >= ATH12K_MIN_6GHZ_FREQ) {"""
new_mac_5g_head = """\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ath12k_get_phy_id(ar, WMI_HOST_WLAN_5GHZ_CAP);
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tif (reg_cap->high_5ghz_chan >= ATH12K_MIN_6GHZ_FREQ) {"""
old_mac_5g_dup = """\t\t\tif (ab->hw_params->single_pdev_only) {
\t\t\t\tphy_id = ath12k_get_phy_id(ar, WMI_HOST_WLAN_5GHZ_CAP);
\t\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t\t}
"""
if mac_source.count(old_mac_5g_head) != 1 or mac_source.count(old_mac_5g_dup) != 1:
    raise SystemExit("Review ath12k mac.c 5 GHz reg_cap selection")
board_mac = output / "opd2404" / mac_path.name
mac_source = mac_source.replace(old_mac_5g_head, new_mac_5g_head, 1).replace(old_mac_5g_dup, "", 1)
# The WCN7850 firmware implements IEEE80211_HW_SUPPORTS_PS and the
# dynamic inactivity timer. mac80211 also needs the policy on its netdev.
mac_source = replace_once(mac_source, "\tieee80211_hw_set(hw, SUPPORTS_PS);",
                          """\tieee80211_hw_set(hw, SUPPORTS_PS);
    wiphy->flags |= WIPHY_FLAG_PS_ON_BY_DEFAULT;
    hw->conf.dynamic_ps_timeout = 200;""")
mac_source = replace_once(mac_source, "\tenable_ps = arvif->ahvif->ps;",
                          """\textern int opd2404_awdl_awake;
    enable_ps = arvif->ahvif->ps && !READ_ONCE(opd2404_awdl_awake);""")
mac_source = replace_once(mac_source, "\t\ttimeout = conf->dynamic_ps_timeout;",
                          "\t\tconf->dynamic_ps_timeout = 200;\n\t\ttimeout = conf->dynamic_ps_timeout;")
# A failed command cannot confirm either mode. Keep live errors for the
# worker's bounded retries, but never carry a result across station lifetimes.
ps_disassoc = "static void ath12k_bss_disassoc(struct ath12k *ar,"
mac_source = replace_once(mac_source, ps_disassoc, """static void opd2404_record_ps(bool up, bool enable_ps, int ret)
{
    extern int opd2404_ps_programmed, opd2404_ps_last_err, opd2404_ps_valid;
    WRITE_ONCE(opd2404_ps_programmed, up && !ret && enable_ps);
    WRITE_ONCE(opd2404_ps_last_err, up ? ret : 0);
    WRITE_ONCE(opd2404_ps_valid, up && !ret);
}

""" + ps_disassoc)
ps_down = "\n\tarvif->is_up = false;\n"
mac_source = replace_once(mac_source, ps_down, ps_down +
                          "\tif (arvif->ahvif->vdev_type == WMI_VDEV_TYPE_STA)\n"
                          "\t\topd2404_record_ps(false, false, 0);\n")
# Defer firmware 11D offload scan by 5 s on fresh radio bring-up so the first
# cold-boot / cold-wake AUTO-JOIN scan (e.g. single-channel 5g44/20) finishes
# immediately (~150 ms) instead of queuing behind a ~7 s full-band 11D scan.
# If still unassociated after 5 s, 11D runs normally to learn the country code.
mac_source = replace_once(
    mac_source,
    "\targ.vdev_id = vdev_id;\n\targ.start_interval_msec = 0;\n\targ.scan_period_msec = ATH12K_SCAN_11D_INTERVAL;",
    "\targ.vdev_id = vdev_id;\n\targ.start_interval_msec = 5000;\n\targ.scan_period_msec = ATH12K_SCAN_11D_INTERVAL;",
)
ps_param_err = (
    '\t\t\tath12k_warn(ar->ab, "failed to set inactivity time for vdev %d: %i\\n",\n'
    "\t\t\t\t    arvif->vdev_id, ret);\n"
    "\t\t\treturn;"
)
mac_source = replace_once(mac_source, ps_param_err,
                          "\t\t\topd2404_record_ps(arvif->is_up, enable_ps, ret);\n" + ps_param_err)
ps_send = "\tret = ath12k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, psmode);"
mac_source = replace_once(mac_source, ps_send, ps_send +
                          "\n\topd2404_record_ps(arvif->is_up, enable_ps, ret);")
# Restrict the survey to 1..13, 36..64, 100..144, 149..165. The original
# flags are also propagated when cfg80211 recomputes regulatory permissions.
for channel in (*range(52, 65, 4), *range(100, 145, 4)):
    entry = f"CHAN5G({channel}, {5000 + channel * 5}, 0)"
    mac_source = replace_once(mac_source, entry, entry[:-2] + "IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR)")

# OPD2404 / WCN7850 peer_id == 0 datapath fix:
# WCN7850 firmware legitimately assigns peer_id 0 via HTT_T2H_MSG_TYPE_PEER_MAP2
# (especially on reconnects after peer delete/recreate). ath12k_dp_link_peer_assign()
# installs peer_id 0 at dp_hw->dp_peers[0], but ath12k_dp_peer_find_by_peerid()
# rejected !peer_id, causing RX decryption/802.3 delivery (DHCP/ARP/data), TX rate
# updates, and TX completion lookups to fail ("dp_tx: failed to find the peer with
# peer_id 0") while unencrypted EAPOL still passed on slow path -> Wi-Fi "!" wedge.
dp_peer_path = Path("out/ath12k-src/dp_peer.c")
dp_peer_source = (module / dp_peer_path).read_text()
old_dp_peer_find = """\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)
\t\treturn NULL;

\tindex = ath12k_dp_peer_get_peerid_index(dp, peer_id);

\treturn rcu_dereference(dp_pdev->dp_hw->dp_peers[index]);"""
new_dp_peer_find = """\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)
\t\treturn NULL;

\tindex = ath12k_dp_peer_get_peerid_index(dp, peer_id);
\tif (index >= MAX_DP_PEER_LIST_SIZE)
\t\treturn NULL;

\treturn rcu_dereference(dp_pdev->dp_hw->dp_peers[index]);"""
if dp_peer_source.count(old_dp_peer_find) != 1:
    raise SystemExit("Review ath12k dp_peer.c peer_id == 0 lookup check")
board_dp_peer = output / "opd2404" / dp_peer_path.name
dp_peer_source = dp_peer_source.replace(old_dp_peer_find, new_dp_peer_find, 1)

# Peer tables while the firmware starts again: ath12k_core_reconfigure_on_crash() frees them and then waits for the firmware. The shim
# runs other work in that wait, and a station removed in it (ath12k_mac_op_sta_statistics) read the freed table: panic of 2026-12-27.
# patches/wifi/module/40-restart.patch keeps requests out of that time; mac80211's own timers can still come.
def without_table(source, table, name, places):
    for before, after in places:
        if source.count(before) != 1:
            raise SystemExit(f"Review ath12k {name}: {before.strip().splitlines()[0]}")
        source = source.replace(before, f"\tif (!{table})\n\t\treturn {after};\n\n" + before)
    return source
board_dp_peer.write_text(without_table(dp_peer_source, "dp->rhead_peer_addr", "dp_peer.c", (
    ("\treturn rhashtable_lookup_fast(dp->rhead_peer_addr, addr,", "NULL"),
    ("\ttmp = rhashtable_lookup_get_insert_fast(dp->rhead_peer_addr,", "-ESHUTDOWN"),
    ("\tret = rhashtable_remove_fast(dp->rhead_peer_addr,", "0"),
)))
peer_path = Path("out/ath12k-src/peer.c")
board_peer = output / "opd2404" / peer_path.name
board_peer.write_text(without_table((module / peer_path).read_text(), "ab->rhead_sta_addr", "peer.c", (
    ("\treturn rhashtable_lookup_fast(ab->rhead_sta_addr, addr,", "NULL"),
    ("\ttmp = rhashtable_lookup_get_insert_fast(ab->rhead_sta_addr,", "-ESHUTDOWN"),
    ("\tret = rhashtable_remove_fast(ab->rhead_sta_addr,", "0"),
)))

dp_h_path = Path("out/ath12k-src/dp.h")
dp_h_source = (module / dp_h_path).read_text()
dp_h_source = replace_once(
    dp_h_source,
    "#define DP_RXDMA_BUF_RING_SIZE\t\t512",
    "#ifndef DP_RXDMA_BUF_RING_SIZE\n#define DP_RXDMA_BUF_RING_SIZE\t\t4096\n#endif",
)
dp_h_source = replace_once(
    dp_h_source,
    "#define DP_RX_MAC_BUF_RING_SIZE\t\t128",
    "#ifndef DP_RX_MAC_BUF_RING_SIZE\n#define DP_RX_MAC_BUF_RING_SIZE\t\t2048\n#endif",
)
(output / "opd2404" / dp_h_path.name).write_text(dp_h_source)
staged_dp_h = module / dp_h_path
if staged_dp_h.is_symlink():
    staged_dp_h.unlink()
staged_dp_h.write_text(dp_h_source)

dp_rx_path = Path("out/ath12k-src/dp_rx.c")
dp_rx_source = (module / dp_rx_path).read_text()
old_dp_rx_find = """\tif (rxcb->peer_id)
\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);"""
new_dp_rx_find = """\tif (rxcb->peer_id < ATH12K_DP_PEER_ID_INVALID)
\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);"""
if dp_rx_source.count(old_dp_rx_find) != 1:
    raise SystemExit("Review ath12k dp_rx.c peer_id == 0 lookup check")
# OPD2404 / WCN7850: 恢复主线 Linux RXDMA 环尺寸（4096/2048），避免 160 MHz 2x2 高吞吐突发触发固件 RDDM。
old_refill_ring = """\tret = ath12k_dp_srng_setup(ab,
\t\t\t\t   &dp->rx_refill_buf_ring.refill_buf_ring,
\t\t\t\t   HAL_RXDMA_BUF, 0, 0,
\t\t\t\t   DP_RXDMA_BUF_RING_SIZE);"""
new_refill_ring = """\tret = ath12k_dp_srng_setup(ab,
\t\t\t\t   &dp->rx_refill_buf_ring.refill_buf_ring,
\t\t\t\t   HAL_RXDMA_BUF, 0, 0,
\t\t\t\t   4096);"""
old_mac_ring = """\t\t\tret = ath12k_dp_srng_setup(ab,
\t\t\t\t\t\t   &dp->rx_mac_buf_ring[i],
\t\t\t\t\t\t   HAL_RXDMA_BUF, 1,
\t\t\t\t\t\t   i, DP_RX_MAC_BUF_RING_SIZE);"""
new_mac_ring = """\t\t\tret = ath12k_dp_srng_setup(ab,
\t\t\t\t\t\t   &dp->rx_mac_buf_ring[i],
\t\t\t\t\t\t   HAL_RXDMA_BUF, 1,
\t\t\t\t\t\t   i, 2048);"""
if dp_rx_source.count(old_refill_ring) != 1 or dp_rx_source.count(old_mac_ring) != 1:
    raise SystemExit("Review ath12k dp_rx.c RXDMA ring setup sizes")
board_dp_rx = output / "opd2404" / dp_rx_path.name
# Keep AWDL-only traffic on the existing bounded WMI skb/IDR path.
# No new PCIe mappings, MHI callbacks or firmware payloads are needed.
board_awdl = output / "opd2404/ath12k_awdl.c"
board_awdl.write_text(r"""/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Included by the generated mac.c for access to its vdev completion and
 * mgmt TX helpers. Only the nw_wifi_step owner can touch these objects. */
#include "PadWifiAwdlBridge.h"
#define PAD_AWDL_VDEV 1u
extern struct ieee80211_hw *opd2404_ath12k_hw(void);
extern int opd2404_wifi_set_ps_policy(int awake);
extern int opd2404_awdl_awake, opd2404_ps_programmed, opd2404_ps_last_err;
extern void opd2404_awdl_request_tsf(struct ath12k *ar);

int opd2404_ath12k_sync_ps(struct wireless_dev *wdev, int want)
{
    struct ieee80211_vif *vif;
    struct ath12k_vif *ahvif;
    struct ath12k_link_vif *arvif;

    if (!wdev)
        return -ENODEV;
    vif = wdev_to_ieee80211_vif(wdev);
    if (!vif || vif->type != NL80211_IFTYPE_STATION)
        return -EOPNOTSUPP;
    ahvif = ath12k_vif_to_ahvif(vif);
    arvif = &ahvif->deflink;
    if (!arvif->ar || !arvif->is_created || !arvif->is_up) {
        opd2404_record_ps(false, false, 0);
        return 0;
    }
    ahvif->ps = want != 0;
    WRITE_ONCE(opd2404_ps_last_err, 0);
    ath12k_mac_vif_setup_ps(arvif);
    return READ_ONCE(opd2404_ps_last_err);
}

static const u8 pad_awdl_bssid[] = { 0, 0x25, 0, 0xff, 0x94, 0x73 };
static struct {
    struct ath12k *ar;
    struct ieee80211_vif *vif;
    struct ath12k_link_vif *link;
    bool started, up;
    u32 freq;
    u8 peers[OPD_AWDL_MAX_PEERS + 1][ETH_ALEN]; /* slot 0 is the AP itself */
    unsigned count;
} awdl;

static struct ath12k *pad_awdl_radio(struct ieee80211_hw *hw)
{
    struct ath12k_hw *ah = ath12k_hw_to_ah(hw);
    struct ath12k *ar;
    int i;
    for_each_ar(ah, ar, i) {
        if (ar->pdev->cap.supported_bands & WMI_HOST_WLAN_5GHZ_CAP)
            return ar;
    }
    return NULL;
}

static bool pad_awdl_allowed(struct ath12k *ar, struct ieee80211_channel *ch)
{
    if (!ch || (ch->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_IR |
                             IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_20MHZ)))
        return false;
    if (ch->band == NL80211_BAND_2GHZ)
        return (ar->pdev->cap.supported_bands & WMI_HOST_WLAN_2GHZ_CAP) != 0;
    return ch->band == NL80211_BAND_5GHZ && ch->center_freq <= 5825;
}

static void pad_awdl_drop_peer(struct ath12k *ar, u8 *mac)
{
    ath12k_dp_peer_cleanup(ar, PAD_AWDL_VDEV, mac);
    ath12k_peer_delete(ar, PAD_AWDL_VDEV, mac);
    ath12k_dp_peer_delete(&ar->ah->dp_hw, mac, NULL);
}

static int pad_awdl_add_peer(struct ath12k *ar, const u8 *mac, bool self)
{
    struct ath12k_dp_peer_create_params dp = { .ucast_ra_only = self };
    struct ath12k_wmi_peer_create_arg create = {
        .vdev_id = PAD_AWDL_VDEV, .peer_addr = mac,
        .peer_type = self ? WMI_PEER_TYPE_BSS : WMI_PEER_TYPE_DEFAULT,
    };
    u8 *slot;
    int err;
    for (unsigned i = 0; i < awdl.count; ++i)
        if (ether_addr_equal(awdl.peers[i], mac)) return 0;
    if (awdl.count == ARRAY_SIZE(awdl.peers)) return -ENOSPC;
    slot = awdl.peers[awdl.count];
    ether_addr_copy(slot, mac);
    /* Never adopt an en0 peer or tear it down on a duplicate address. */
    err = ath12k_dp_peer_create(&ar->ah->dp_hw, slot, &dp);
    if (err) return err;
    err = ath12k_peer_create(ar, awdl.link, NULL, &create);
    if (err) goto remove_dp;
    err = ath12k_dp_peer_setup(ar, PAD_AWDL_VDEV, slot);
    if (err) goto remove_peer;
    if (!self) {
        struct ath12k_wmi_peer_assoc_arg *assoc = kzalloc(sizeof(*assoc), GFP_KERNEL);
        if (!assoc) { err = -ENOMEM; goto cleanup; }
        ether_addr_copy(assoc->peer_mac, mac);
        assoc->vdev_id = PAD_AWDL_VDEV;
        assoc->peer_new_assoc = 1;
        assoc->peer_associd = awdl.count;
        assoc->auth_flag = assoc->is_wme_set = assoc->qos_flag = true;
        assoc->peer_listen_intval = 1;
        assoc->peer_nss = 1;
        assoc->ht_flag = true;
        assoc->peer_ht_caps = IEEE80211_HT_CAP_SGI_20;
        assoc->peer_max_mpdu = 65535;
        assoc->peer_rate_caps = WMI_HOST_RC_HT_FLAG | WMI_HOST_RC_SGI_FLAG;
        assoc->peer_phymode = awdl.freq >= 5000 ? MODE_11NA_HT20 : MODE_11NG_HT20;
        assoc->peer_ht_rates.num_rates = 8;
        for (int i = 0; i < 8; ++i) assoc->peer_ht_rates.rates[i] = i;
        struct ieee80211_supported_band *sb = ath12k_ar_to_hw(ar)->wiphy->bands[
            awdl.freq >= 5000 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ];
        int nr = min_t(int, sb->n_bitrates, ARRAY_SIZE(assoc->peer_legacy_rates.rates));
        assoc->peer_legacy_rates.num_rates = nr;
        for (int i = 0; i < nr; ++i)
            assoc->peer_legacy_rates.rates[i] = ath12k_mac_bitrate_to_rate(sb->bitrates[i].bitrate);
        reinit_completion(&ar->peer_assoc_done);
        err = ath12k_wmi_send_peer_assoc_cmd(ar, assoc);
        kfree(assoc);
        if (!err && !wait_for_completion_timeout(&ar->peer_assoc_done, HZ)) err = -ETIMEDOUT;
        if (!err) err = ath12k_wmi_set_peer_param(ar, mac, PAD_AWDL_VDEV, WMI_PEER_AUTHORIZE, 1);
        if (err) goto cleanup;
    }
    ++awdl.count;
    return 0;
cleanup:
    ath12k_dp_peer_cleanup(ar, PAD_AWDL_VDEV, slot);
remove_peer:
    ath12k_peer_delete(ar, PAD_AWDL_VDEV, slot);
remove_dp:
    ath12k_dp_peer_delete(&ar->ah->dp_hw, slot, NULL);
    return err;
}

int opd2404_ath12k_awdl_peer(const u8 mac[6], int present)
{
    struct ath12k *ar = awdl.ar;
    int err = 0;
    if (!awdl.up || !ar || !is_valid_ether_addr(mac)) return -EINVAL;
    wiphy_lock(ath12k_ar_to_hw(ar)->wiphy);
    if (present) {
        err = pad_awdl_add_peer(ar, mac, false);
    } else {
        for (unsigned i = 1; i < awdl.count; i++) {
            if (!ether_addr_equal(mac, awdl.peers[i])) continue;
            pad_awdl_drop_peer(ar, awdl.peers[i]);
            --awdl.count;
            if (i < awdl.count) ether_addr_copy(awdl.peers[i], awdl.peers[awdl.count]);
            break;
        }
    }
    wiphy_unlock(ath12k_ar_to_hw(ar)->wiphy);
    return err;
}

static int pad_awdl_stop_locked(struct ath12k *ar)
{
    int err = awdl.up ? ath12k_wmi_vdev_down(ar, PAD_AWDL_VDEV) : 0;
    awdl.up = false;
    if (awdl.started) {
        reinit_completion(&ar->vdev_setup_done);
        int stop = ath12k_wmi_vdev_stop(ar, PAD_AWDL_VDEV);
        if (!stop) stop = ath12k_mac_vdev_setup_sync(ar);
        if (stop) return stop;
    }
    awdl.started = false;
    return err;
}

static void pad_awdl_delete_locked(struct ath12k *ar)
{
    struct ath12k_base *ab = ar->ab;
    pad_awdl_stop_locked(ar);
    while (awdl.count) pad_awdl_drop_peer(ar, awdl.peers[--awdl.count]);
    reinit_completion(&ar->vdev_delete_done);
    bool deleted = !ath12k_wmi_vdev_delete(ar, PAD_AWDL_VDEV) &&
        wait_for_completion_timeout(&ar->vdev_delete_done, ATH12K_VDEV_DELETE_TIMEOUT_HZ);
    idr_for_each(&ar->txmgmt_idr, ath12k_mac_vif_txmgmt_idr_remove, awdl.vif);
    ar->allocated_vdev_map &= ~BIT_ULL(PAD_AWDL_VDEV);
    /* Quarantine a vdev that firmware has not released until radio reset. */
    if (deleted) {
        ab->free_vdev_map |= BIT_ULL(PAD_AWDL_VDEV);
        ab->free_vdev_stats_id_map &= ~BIT_ULL(awdl.link->vdev_stats_id);
        ar->num_created_vdevs--;
    }
    kfree(awdl.vif);
    memset(&awdl, 0, sizeof(awdl));
}

void opd2404_ath12k_awdl_stop(void)
{
    if (awdl.ar) {
        struct wiphy *wiphy = ath12k_ar_to_hw(awdl.ar)->wiphy;
        wiphy_lock(wiphy);
        pad_awdl_delete_locked(awdl.ar);
        wiphy_unlock(wiphy);
    }
    if (READ_ONCE(opd2404_awdl_awake)) opd2404_wifi_set_ps_policy(0);
}

/* PCI fault: firmware is gone. Let the normal PCI remove drain peers and
 * pending skbs first. Never issue commands or dereference the retired ar. */
void opd2404_awdl_after_remove(void)
{
    kfree(awdl.vif);
    memset(&awdl, 0, sizeof(awdl));
}

static int pad_awdl_create_locked(struct ath12k *ar, const u8 *mac)
{
    struct ath12k_base *ab = ar->ab;
    struct ath12k_wmi_vdev_create_arg create = {};
    struct ath12k_vif *av;
    struct ath12k_link_vif *link;
    struct ath12k_dp_link_vif *dp;
    int err;
    if (!(ab->free_vdev_map & BIT_ULL(PAD_AWDL_VDEV)) ||
        ar->num_created_vdevs >= TARGET_NUM_VDEVS(ab)) return -EBUSY;
    struct ieee80211_vif *vif = kzalloc(sizeof(*vif) + sizeof(*av), GFP_KERNEL);
    if (!vif) return -ENOMEM;
    vif->type = NL80211_IFTYPE_AP;
    ether_addr_copy(vif->addr, mac);
    av = ath12k_vif_to_ahvif(vif);
    av->vif = vif;
    av->ah = ar->ah;
    av->vdev_type = WMI_VDEV_TYPE_AP;
    av->vdev_subtype = WMI_VDEV_SUBTYPE_NONE;
    av->links_map = BIT(0);
    link = &av->deflink;
    link->ar = ar;
    link->ahvif = av;
    link->vdev_id = PAD_AWDL_VDEV;
    spin_lock_init(&link->link_stats_lock);
    rcu_assign_pointer(av->link[0], link);
    ether_addr_copy(link->bssid, mac);
    create.if_id = PAD_AWDL_VDEV;
    create.type = WMI_VDEV_TYPE_AP;
    create.subtype = WMI_VDEV_SUBTYPE_NONE;
    create.pdev_id = ar->pdev->pdev_id;
    create.mbssid_flags = WMI_VDEV_MBSSID_FLAGS_NON_MBSSID_AP;
    create.if_stats_id = ath12k_mac_get_vdev_stats_id(link);
    if (create.if_stats_id == ATH12K_INVAL_VDEV_STATS_ID) { kfree(vif); return -ENOSPC; }
    for (int band = NL80211_BAND_2GHZ; band <= NL80211_BAND_5GHZ; ++band) {
        create.chains[band].tx = ar->num_tx_chains;
        create.chains[band].rx = ar->num_rx_chains;
    }
    err = ath12k_wmi_vdev_create(ar, vif->addr, &create);
    if (err) {
        ab->free_vdev_stats_id_map &= ~BIT_ULL(create.if_stats_id);
        kfree(vif);
        return err;
    }
    ar->num_created_vdevs++;
    ab->free_vdev_map &= ~BIT_ULL(PAD_AWDL_VDEV);
    ar->allocated_vdev_map |= BIT_ULL(PAD_AWDL_VDEV);
    awdl.vif = vif;
    awdl.link = link;
    awdl.ar = ar;
    link->is_created = true;
    dp = ath12k_dp_vif_to_dp_link_vif(&av->dp_vif, 0);
    dp->vdev_id = PAD_AWDL_VDEV;
    dp->lmac_id = ar->lmac_id;
    dp->pdev_idx = ar->pdev_idx;
    err = ath12k_wmi_vdev_set_param_cmd(ar, PAD_AWDL_VDEV, WMI_VDEV_PARAM_TX_ENCAP_TYPE, ATH12K_HW_TXRX_RAW);
    if (!err) err = ath12k_wmi_vdev_set_param_cmd(ar, PAD_AWDL_VDEV, WMI_VDEV_PARAM_RX_DECAP_TYPE, ATH12K_HW_TXRX_RAW);
    if (!err) err = pad_awdl_add_peer(ar, mac, true);
    return err;
}

int opd2404_ath12k_awdl_start(const u8 mac[6], u32 freq)
{
    struct ieee80211_hw *hw = opd2404_ath12k_hw();
    struct ath12k *ar = hw ? pad_awdl_radio(hw) : NULL;
    struct wmi_vdev_start_req_arg start = {};
    struct ath12k_wmi_vdev_up_params up = {};
    int err;
    if (!ar || !is_valid_ether_addr(mac) || ar->ah->state != ATH12K_HW_STATE_ON) return -ENETDOWN;
    if (!test_bit(ATH12K_FLAG_RAW_MODE, &ar->ab->dev_flags)) return -EOPNOTSUPP;
    struct ieee80211_channel *ch = ieee80211_get_channel(hw->wiphy, freq);
    if (!pad_awdl_allowed(ar, ch)) return -EINVAL;
    err = opd2404_wifi_set_ps_policy(1);
    if (!err && READ_ONCE(opd2404_ps_programmed)) err = -EAGAIN;
    if (err) goto restore;
    wiphy_lock(hw->wiphy);
    if (!pad_awdl_allowed(ar, ch)) { err = -EINVAL; goto out; }
    if (awdl.ar && !ether_addr_equal(mac, awdl.vif->addr)) pad_awdl_delete_locked(ar);
    if (!awdl.ar) {
        err = pad_awdl_create_locked(ar, mac);
        if (err) goto out;
    }
    if (awdl.up && awdl.freq == freq) goto out;
    /* Do not send a beacon template or change the station's channel context. */
    if (awdl.started) {
        err = pad_awdl_stop_locked(ar);
        if (err) goto out;
        while (awdl.count > 1) pad_awdl_drop_peer(ar, awdl.peers[--awdl.count]);
    }
    start.vdev_id = PAD_AWDL_VDEV;
    start.bcn_intval = 1000;
    start.dtim_period = 1;
    start.freq = start.band_center_freq1 = freq;
    start.mode = ch->band == NL80211_BAND_5GHZ ? MODE_11NA_HT20 : MODE_11NG_HT20;
    start.max_power = ch->max_power;
    start.max_reg_power = ch->max_reg_power;
    start.max_antenna_gain = ch->max_antenna_gain;
    start.pref_tx_streams = ar->num_tx_chains;
    start.pref_rx_streams = ar->num_rx_chains;
    start.punct_bitmap = 0xffffffff;
    start.mbssid_flags = WMI_VDEV_MBSSID_FLAGS_NON_MBSSID_AP;
    reinit_completion(&ar->vdev_setup_done);
    err = ath12k_wmi_vdev_start(ar, &start, false);
    if (err) goto out;
    awdl.started = true;
    err = ath12k_mac_vdev_setup_sync(ar);
    if (err) goto out;
    up.vdev_id = PAD_AWDL_VDEV;
    up.bssid = pad_awdl_bssid;
    err = ath12k_wmi_vdev_up(ar, &up);
    if (!err) {
        awdl.freq = freq;
        awdl.up = true;
        opd2404_awdl_request_tsf(ar);
    }
out:
    if (err && awdl.ar) pad_awdl_delete_locked(ar);
    wiphy_unlock(hw->wiphy);
restore:
    if (err) opd2404_wifi_set_ps_policy(0);
    return err;
}

u32 opd2404_awdl_tx_freq(struct ath12k *ar)
{
    return awdl.up && awdl.ar == ar ? awdl.freq : 0;
}

int opd2404_ath12k_awdl_tx(const u8 *raw, size_t len, u32 freq)
{
    struct ath12k *ar = awdl.ar;
    if (!ar || !awdl.up || awdl.freq != freq) return -ENETDOWN;
    if (!raw || len < 24 || len > 4096 || !ether_addr_equal(raw + 16, pad_awdl_bssid) ||
        !ether_addr_equal(raw + 10, awdl.vif->addr)) return -EINVAL;
    struct wiphy *wiphy = ath12k_ar_to_hw(ar)->wiphy;
    if (!pad_awdl_allowed(ar, ieee80211_get_channel(wiphy, freq))) return -EINVAL;
    if (atomic_read(&ar->num_pending_mgmt_tx) >= ATH12K_TX_MGMT_NUM_PENDING_MAX / 2)
        return -EBUSY;
    struct sk_buff *skb = dev_alloc_skb(len + 64);
    if (!skb) return -ENOMEM;
    skb_reserve(skb, 32);
    skb_put_data(skb, raw, len);
    memset(IEEE80211_SKB_CB(skb), 0, sizeof(struct ieee80211_tx_info));
    if (is_multicast_ether_addr(raw + 4)) IEEE80211_SKB_CB(skb)->flags |= IEEE80211_TX_CTL_NO_ACK;
    struct ath12k_skb_cb *cb = ATH12K_SKB_CB(skb);
    cb->vif = awdl.vif;
    cb->flags = OPD_AWDL_PRIVATE_SKB;
    wiphy_lock(wiphy);
    atomic_inc(&ar->num_pending_mgmt_tx);
    int err = ath12k_mac_mgmt_tx_wmi(ar, awdl.link, skb);
    if (err) {
        atomic_dec(&ar->num_pending_mgmt_tx);
        dev_kfree_skb(skb);
    }
    wiphy_unlock(wiphy);
    return err;
}
""")
board_mac.write_text(mac_source + '\n#include "ath12k_awdl.c"\n')

rx_mark = "\tu8 decap = rx_info->decap_type;"
dp_rx_source = replace_once(dp_rx_source, rx_mark, rx_mark + """
    extern int opd2404_ath12k_awdl_rx(const u8 *, size_t, u32, int);
    if ((decap == DP_RX_DECAP_TYPE_RAW || decap == DP_RX_DECAP_TYPE_NATIVE_WIFI) &&
        !(status->flag & (RX_FLAG_FAILED_FCS_CRC | RX_FLAG_MMIC_ERROR)) &&
        opd2404_ath12k_awdl_rx(msdu->data, msdu->len, status->freq, status->signal)) {
        dev_kfree_skb(msdu);
        return;
    }""")
board_dp_rx.write_text(
    dp_rx_source.replace(old_dp_rx_find, new_dp_rx_find, 1)
                .replace(old_refill_ring, new_refill_ring, 1)
                .replace(old_mac_ring, new_mac_ring, 1)
)

wmi_path = Path("out/ath12k-src/wmi.c")
board_wmi = output / "opd2404" / wmi_path.name
wmi = (module / wmi_path).read_text()
wmi = replace_once(
    wmi,
    '\tif (ret == -EAGAIN)\n\t\tath12k_warn(wmi_ab->ab, "wmi command %d timeout\\n", cmd_id);',
    '\tif (ret == -EAGAIN) {\n'
    '\t\tath12k_warn(wmi_ab->ab, "wmi command %d timeout\\n", cmd_id);\n'
    '\t} else if (!ret) {\n'
    '\t\textern void opd2404_wmi_note_send_ok(void);\n'
    '\t\topd2404_wmi_note_send_ok();\n'
    '\t}',
)
wmi = replace_once(wmi, "memcpy(&cmd->new_alpha2, &arg->alpha2, sizeof(arg->alpha2));",
                   """cmd->new_alpha2 = cpu_to_le32((u32)arg->alpha2[0] | ((u32)arg->alpha2[1] << 8));""")
# Upstream ath12k_wmi_send_scan_start_cmd() sets arg->scan_priority but omits
# cmd->scan_priority, leaving it 0 (WMI_SCAN_PRIORITY_VERY_LOW) on the wire so
# firmware 11D scans starve host scans for ~7 s. Program cmd->scan_priority and
# keep MEDIUM priority while 11D is preparing or running.
wmi = replace_once(
    wmi,
    "\tif (ar->state_11d == ATH12K_11D_PREPARING)\n"
    "\t\targ->scan_priority = WMI_SCAN_PRIORITY_MEDIUM;\n"
    "\telse\n"
    "\t\targ->scan_priority = WMI_SCAN_PRIORITY_LOW;\n"
    "\tcmd->notify_scan_events = cpu_to_le32(arg->notify_scan_events);",
    "\tif (ar->state_11d == ATH12K_11D_PREPARING ||\n"
    "\t    ar->state_11d == ATH12K_11D_RUNNING)\n"
    "\t\targ->scan_priority = WMI_SCAN_PRIORITY_MEDIUM;\n"
    "\telse\n"
    "\t\targ->scan_priority = WMI_SCAN_PRIORITY_LOW;\n"
    "\tcmd->scan_priority = cpu_to_le32(arg->scan_priority);\n"
    "\tcmd->notify_scan_events = cpu_to_le32(arg->notify_scan_events);",
)
if "ath12k_wmi_cmd_send(wmi, skb, WMI_SET_CURRENT_COUNTRY_CMDID)" not in wmi:
    raise SystemExit("Review WCN7850 current-country command")

wmi = replace_once(wmi, "int ath12k_wmi_mgmt_send(", r"""
#include "PadWifiAwdlBridge.h"
extern u32 opd2404_awdl_tx_freq(struct ath12k *ar);
void opd2404_awdl_request_tsf(struct ath12k *ar)
{
    struct sk_buff *skb = ath12k_wmi_alloc_skb(ar->wmi->wmi_ab, 20);
    if (!skb) return;
    __le32 *words = (__le32 *)skb->data;
    words[0] = ath12k_wmi_tlv_cmd_hdr(WMI_TAG_VDEV_TSF_TSTAMP_ACTION_CMD, 20);
    words[1] = cpu_to_le32(1);
    words[2] = cpu_to_le32(4);
    if (ath12k_wmi_cmd_send(ar->wmi, skb, WMI_VDEV_TSF_TSTAMP_ACTION_CMDID)) dev_kfree_skb(skb);
}

int ath12k_wmi_mgmt_send(""")
wmi = replace_once(wmi, "cmd->tlv_header = ath12k_wmi_tlv_cmd_hdr(WMI_TAG_MGMT_TX_SEND_CMD,",
                   """bool awdl_data = (ATH12K_SKB_CB(frame)->flags & OPD_AWDL_PRIVATE_SKB) &&
                         ieee80211_is_data(hdr->frame_control);
    cmd->tlv_header = ath12k_wmi_tlv_cmd_hdr(awdl_data ? WMI_TAG_OFFCHAN_DATA_TX_SEND_CMD :
                                                       WMI_TAG_MGMT_TX_SEND_CMD,""")
# A private vdev is not a station remain-on-channel request. Pass its
# validated frequency to WMI without changing en0's ROC or scan state.
wmi = replace_once(wmi, "cmd->chanfreq = cpu_to_le32(ath12k_wmi_mgmt_get_freq(ar, info));",
                   """cmd->chanfreq = cpu_to_le32((ATH12K_SKB_CB(frame)->flags & OPD_AWDL_PRIVATE_SKB) ?
                     opd2404_awdl_tx_freq(ar) : ath12k_wmi_mgmt_get_freq(ar, info));""")
wmi = replace_once(wmi, "ath12k_wmi_cmd_send(wmi, skb, WMI_MGMT_TX_SEND_CMDID);",
                   "ath12k_wmi_cmd_send(wmi, skb, awdl_data ? WMI_OFFCHAN_DATA_TX_SEND_CMDID : WMI_MGMT_TX_SEND_CMDID);")
# A late data completion must never remove a recycled en0 management
# descriptor. Match ownership and frame type while the IDR is still locked.
wmi = replace_once(wmi, "u32 status, u32 ack_rssi)", "u32 status, u32 ack_rssi, bool offchan)")
wmi = replace_once(wmi, "le32_to_cpu(tx_compl_param.ack_rssi));",
                   "le32_to_cpu(tx_compl_param.ack_rssi), false);")
find_msdu = "msdu = idr_find(&ar->txmgmt_idr, desc_id);"
wmi = replace_once(wmi, find_msdu, find_msdu + """
    if (msdu && offchan != ((ATH12K_SKB_CB(msdu)->flags & OPD_AWDL_PRIVATE_SKB) &&
                             ieee80211_is_data(((struct ieee80211_hdr *)msdu->data)->frame_control))) {
        spin_unlock_bh(&ar->txmgmt_idr_lock);
        return -ENOENT;
    }""")
# The status union aliases driver_data. Snapshot our ownership before mac80211
# zeroes that union so a private vdev frame never reaches station TX status.
unmap = "dma_unmap_single(ar->ab->dev, skb_cb->paddr, msdu->len, DMA_TO_DEVICE);"
wmi = replace_once(wmi, unmap, unmap + "\n    const bool awdl_skb = (skb_cb->flags & OPD_AWDL_PRIVATE_SKB) != 0;")
wmi = replace_once(wmi, "\tieee80211_tx_status_irqsafe(ath12k_ar_to_hw(ar), msdu);",
                   """    if (awdl_skb) dev_kfree_skb_any(msdu);
    else ieee80211_tx_status_irqsafe(ath12k_ar_to_hw(ar), msdu);""")
wmi = replace_once(wmi, "\tcase WMI_MGMT_RX_EVENTID:", r"""
    case WMI_VDEV_TSF_REPORT_EVENTID: { /* 0x5005 */
        const u8 *p = skb->data;
        if (skb->len >= 24 && get_unaligned_le16(p + 2) == WMI_TAG_VDEV_TSF_REPORT_EVENT &&
            get_unaligned_le16(p) >= 20 && get_unaligned_le16(p) <= skb->len - 4 &&
            get_unaligned_le32(p + 4) == 1)
            opd2404_ath12k_awdl_tsf(get_unaligned_le64(p + 8));
        break;
    }
    case WMI_OFFCHAN_DATA_TX_COMPLETION_EVENTID: {
        const u8 *p = skb->data;
        if (skb->len < 12 || get_unaligned_le16(p + 2) != WMI_TAG_OFFCHAN_DATA_TX_COMPL_EVENT ||
            get_unaligned_le16(p) < 8 || get_unaligned_le16(p) > skb->len - 4) break;
        u32 pdev = get_unaligned_le16(p) >= 12 ? get_unaligned_le32(p + 12) : 0;
        rcu_read_lock();
        struct ath12k *radio = ath12k_mac_get_ar_by_pdev_id(ab, pdev);
        if (radio) wmi_process_mgmt_tx_comp(radio, get_unaligned_le32(p + 4),
                                            get_unaligned_le32(p + 8), 0, true);
        rcu_read_unlock();
        break;
    }
    case WMI_MGMT_RX_EVENTID: /* 0x7001 */""")
mgmt_rssi = "\tstatus->signal = rx_ev.snr + noise_floor;"
wmi = replace_once(wmi, mgmt_rssi, mgmt_rssi + """
    if (opd2404_ath12k_awdl_rx(skb->data, skb->len, status->freq, status->signal)) {
        dev_kfree_skb(skb);
        goto exit;
    }""")
board_wmi.write_text(wmi)


# OPD2404 / WCN7850 5 GHz band preference on SSID-only join (nw_mainline.c):
# Dual-band routers have 6-10 dB higher RSSI on 2.4 GHz than 5 GHz, causing raw RSSI
# selection to pin ui.frequency to 2.4 GHz 20 MHz. Apply a +20 dB preference for
# strong 5 GHz BSSes (>= -78 dBm) so mac80211/ath12k negotiates 5 GHz 11ac/11ax 80/160 MHz.
mainline_path = Path("src/nw_mainline.c")
control_path = Path("src/nw_cfg80211_control.c")
endpoint_path = Path("src/nw_control.c")
wifi_c_path = Path("src/nw_wifi.c")
# Apply the radio changes on top of this board's scan cookies, session
# ownership and SAE selection. Never patch the shared Ath12kWifi checkout.
patched = output / "opd2404"
for path in (mainline_path, control_path, endpoint_path, wifi_c_path):
    shutil.copyfile(module / path, patched / path.name)
for name in ("nw_mainline.patch", "nw_cfg80211_control.patch",
             "module/30-power-save.patch", "module/40-restart.patch"):
    subprocess.run(["patch", "--silent", "--batch", "--forward", "--fuzz=0",
                    "--no-backup-if-mismatch", "-p1", "-i", root / "patches/wifi" / name],
                   cwd=patched, check=True)
board_control = patched / control_path.name
board_endpoint = patched / endpoint_path.name
mainline_source = (patched / mainline_path.name).read_text()
old_join_pick = """  int best_signal = -200;
  for (unsigned i = 0; i < bss_count; i++) {
    const struct nw_bss_info *bss = &bsses[i];
    if (bss->ssid_len != length || memcmp(bss->ssid, ssid, length) ||
        (address && !ether_addr_equal(address, bss->bssid)) || bss->signal_dbm <= best_signal) continue;
    best_signal = bss->signal_dbm; ui.frequency = bss->freq_mhz;
  }"""
new_join_pick = """  int best_score = -400;
  u64 now_ms = lx_boottime_ns() / 1000000ULL;
  for (unsigned i = 0; i < bss_count; i++) {
    const struct nw_bss_info *bss = &bsses[i];
    if (bss->ssid_len != length || memcmp(bss->ssid, ssid, length) ||
        (address && !ether_addr_equal(address, bss->bssid))) continue;
    if (now_ms >= bss_heard[i] && now_ms - bss_heard[i] > 60000u) continue;
    if (!!(bss->caps & 0x10u) != !!password_length) continue;
    int score = bss->signal_dbm;
    if (!address && bss->freq_mhz >= 4900 && bss->signal_dbm >= -78) score += 20;
    if (score <= best_score) continue;
    best_score = score; ui.frequency = bss->freq_mhz;
  }"""
if mainline_source.count(old_join_pick) != 1:
    raise SystemExit("Review nw_mainline.c 5 GHz join preference block")
mainline_disconnect_helper = """
int opd2404_wifi_radio_state(void) {
  lx_shared_spin_lock(&boundary_lock);
  int result = radio.pending ? -1 : (!stopping && radio.enabled ? 1 : 0);
  lx_shared_spin_unlock(&boundary_lock);
  return result;
}
int opd2404_wifi_disconnect_settled(void) {
  bool settled;
  struct net_device *dev = nw_cfg80211_primary();
  lx_shared_spin_lock(&boundary_lock);
  settled = !stopping && !radio.pending &&
            (!ui.operation || ui.operation == NW_CONTROL_SCAN_REQUEST) && status.state < NW_STA_AUTH;
  lx_shared_spin_unlock(&boundary_lock);
  if (!settled) return 0;
  if (dev && dev->ieee80211_ptr && dev->ieee80211_ptr->connected) return 0;
  return 1;
}
"""
board_mainline = output / "opd2404" / mainline_path.name
board_mainline.write_text(
    mainline_source.replace(old_join_pick, new_join_pick, 1) + mainline_disconnect_helper
)

# OPD2404 / WCN7850 MHI re-entry fix across s2idle suspend/resume & PCIe retrain (nw_mhi.c):
# Upstream nw_mhi_pre_load() guarded the 200 ms post-reset settle and pre-image mhi_init_mmio()
# behind `static int done`, causing the second nw_wifi_start() after PCIe power-cycle to offer
# the BHI image immediately without MHI context registers programmed and fail firmware boot.
mhi_path = Path("src/nw_mhi.c")
mhi_source = (module / mhi_path).read_text()
old_mhi_pre_load = """void nw_mhi_pre_load(struct mhi_controller *c) {
  static int done; if (done) return; done = 1;
  lx_delay_ms(NW_BOOT_SETTLE_MS);"""
new_mhi_pre_load = """void nw_mhi_pre_load(struct mhi_controller *c) {
  lx_delay_ms(NW_BOOT_SETTLE_MS);"""
if mhi_source.count(old_mhi_pre_load) != 1:
    raise SystemExit("Review nw_mhi.c nw_mhi_pre_load re-entry guard")
board_mhi = output / "opd2404" / mhi_path.name
board_mhi.write_text(mhi_source.replace(old_mhi_pre_load, new_mhi_pre_load, 1))

# OPD2404 / WCN7850 live PHY mode, channel width, GI, wiphy channels & country code (nw_wifi.c):
wifi_c_source = (patched / wifi_c_path.name).read_text()
old_link_state_tail = """  struct nw_wifi_status updated; nw_wifi_status_get(&updated);
  snprintf(text, size, "freq %u rssi %d tx %u.%u Mbps flags %x mcs %u nss %u bw-code %u gi %u",
           state.freq_mhz, updated.signal_dbm, rate / 10, rate % 10, info.txrate.flags, info.txrate.mcs,
           info.txrate.nss, info.txrate.bw, info.txrate.he_gi);
}"""
new_link_state_tail = """  __atomic_store_n(&opd2404_phy_flags, (u32)info.txrate.flags, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_bw, (u32)info.txrate.bw, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_nss, (u32)info.txrate.nss, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_mcs, (u32)info.txrate.mcs, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_gi, (u32)info.txrate.he_gi, __ATOMIC_RELAXED);
  struct nw_wifi_status updated; nw_wifi_status_get(&updated);
  snprintf(text, size, "freq %u rssi %d tx %u.%u Mbps flags %x mcs %u nss %u bw-code %u gi %u",
           state.freq_mhz, updated.signal_dbm, rate / 10, rate % 10, info.txrate.flags, info.txrate.mcs,
           info.txrate.nss, info.txrate.bw, info.txrate.he_gi);
}
void opd2404_wifi_phy_info(uint32_t *flags, uint32_t *bw, uint32_t *nss, uint32_t *mcs) {
  if (flags) *flags = __atomic_load_n(&opd2404_phy_flags, __ATOMIC_RELAXED);
  if (bw)    *bw    = __atomic_load_n(&opd2404_phy_bw, __ATOMIC_RELAXED);
  if (nss)   *nss   = __atomic_load_n(&opd2404_phy_nss, __ATOMIC_RELAXED);
  if (mcs)   *mcs   = __atomic_load_n(&opd2404_phy_mcs, __ATOMIC_RELAXED);
}
uint32_t opd2404_wifi_phy_gi(void) {
  return __atomic_load_n(&opd2404_phy_gi, __ATOMIC_RELAXED);
}
unsigned opd2404_wifi_supported_freqs(uint16_t *out_mhz, uint8_t *widths, unsigned max_count) {
  if (!out_mhz || !widths || !max_count || !g_hw || !g_hw->wiphy) return 0;
  unsigned n = 0;
  static const enum nl80211_band bands[] = { NL80211_BAND_2GHZ, NL80211_BAND_5GHZ };
  for (unsigned bi = 0; bi < 2 && n < max_count; bi++) {
    struct ieee80211_supported_band *sb = g_hw->wiphy->bands[bands[bi]];
    if (!sb) continue;
    for (int i = 0; i < sb->n_channels && n < max_count; i++) {
      const struct ieee80211_channel *ch = &sb->channels[i];
      if (ch->flags & IEEE80211_CHAN_DISABLED) continue;
      if (ch->center_freq < 2412 || ch->center_freq == 2484 || ch->center_freq > 5825) continue;
      // Same snapshot for both Apple80211 channel views. Only advertise
      // wider modes supported by this band and allowed on this frequency.
      uint8_t mask = 0;
      // Keep these flag bits in sync with PadWifiApple80211.h. The live
      // regulatory domain, not the channel number, determines restrictions.
      if (ch->flags & IEEE80211_CHAN_RADAR) mask |= 4u;
      if (ch->flags & IEEE80211_CHAN_NO_IR) mask |= 8u;
      if (ch->flags & IEEE80211_CHAN_INDOOR_ONLY) mask |= 16u;
      if (bands[bi] == NL80211_BAND_5GHZ &&
          sb->ht_cap.ht_supported && (sb->ht_cap.cap & IEEE80211_HT_CAP_SUP_WIDTH_20_40) &&
          (!(ch->flags & IEEE80211_CHAN_NO_HT40PLUS) || !(ch->flags & IEEE80211_CHAN_NO_HT40MINUS))) {
        mask |= 1u;
        if (sb->vht_cap.vht_supported && !(ch->flags & IEEE80211_CHAN_NO_80MHZ)) {
          mask |= 2u;
          if (!(ch->flags & IEEE80211_CHAN_NO_160MHZ)) mask |= 32u;
        }
      }
      widths[n] = mask;
      out_mhz[n++] = (uint16_t)ch->center_freq;
    }
  }
  return n;
}
void opd2404_wifi_phy_reset(void) {
  __atomic_store_n(&opd2404_phy_flags, 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_bw, 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_nss, 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_mcs, 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_gi, 0u, __ATOMIC_RELAXED);
}
void opd2404_wifi_country(char cc[3]) {
  cc[0] = cc[1] = 'X'; cc[2] = 0;
  if (!g_hw || !g_hw->wiphy) return;
  rcu_read_lock();
  const struct ieee80211_regdomain *regd = rcu_dereference(g_hw->wiphy->regd);
  if (regd && regd->alpha2[0] >= 'A' && regd->alpha2[0] <= 'Z' &&
              regd->alpha2[1] >= 'A' && regd->alpha2[1] <= 'Z') {
    cc[0] = regd->alpha2[0]; cc[1] = regd->alpha2[1];
  }
  rcu_read_unlock();
}
int opd2404_wifi_set_country(const char cc[2]) {
  if (!g_hw || !g_hw->wiphy || !cc) return -ENODEV;
  if (cc[0] < 'A' || cc[0] > 'Z' || cc[1] < 'A' || cc[1] > 'Z') return -EINVAL;
  const u32 country = (u32)cc[0] | ((u32)cc[1] << 8);
  __atomic_store_n(&opd2404_country_requested, country, __ATOMIC_RELEASE);
  __atomic_store_n(&opd2404_country_pending, country, __ATOMIC_RELEASE);
  return 0;
}
#include "PadWifiWowBridge.inc"
"""
old_link_state_head = "void nw_wifi_link_state(char *text, int size) {"
new_link_state_head = r"""
#include "nw_cfg80211_control.h"
static u32 opd2404_country_pending, opd2404_country_requested;
static u32 opd2404_phy_flags, opd2404_phy_bw, opd2404_phy_nss, opd2404_phy_mcs, opd2404_phy_gi;
int opd2404_awdl_awake, opd2404_ps_programmed, opd2404_ps_last_err, opd2404_ps_valid;
int opd2404_wifi_set_ps_policy(int awake);
struct ieee80211_hw *opd2404_ath12k_hw(void) { return g_hw; }

int opd2404_wifi_get_ps(void) {
  if (READ_ONCE(opd2404_awdl_awake)) return 2;
  return READ_ONCE(opd2404_ps_programmed) ? 1 : 0;
}
static void opd2404_country_work(void) {
  if (!g_hw || !g_hw->wiphy->reg_notifier) return;
  u32 cc = __atomic_exchange_n(&opd2404_country_pending, 0, __ATOMIC_ACQ_REL);
  if (!cc) return;
  struct regulatory_request req = {};
  req.initiator = NL80211_REGDOM_SET_BY_USER;
  req.user_reg_hint_type = NL80211_USER_REG_HINT_USER;
  req.alpha2[0] = cc & 255;
  req.alpha2[1] = cc >> 8;
  wiphy_lock(g_hw->wiphy);
  g_hw->wiphy->reg_notifier(g_hw->wiphy, &req);
  wiphy_unlock(g_hw->wiphy);
}

/* Before the first HTT_PPDU_STATS report use the negotiated peer's HE
 * bandwidth, NSS and MCS map. Never infer HE from a 5 GHz frequency. */
static void opd2404_initial_he_rate(const u8 *bssid, struct rate_info *rate) {
  struct net_device *dev = nw_cfg80211_primary();
  if (!dev || !dev->ieee80211_ptr || rate->flags || rate->legacy > 60) return;
  rcu_read_lock();
  struct ieee80211_vif *vif = wdev_to_ieee80211_vif(dev->ieee80211_ptr);
  struct ieee80211_sta *sta = vif ? ieee80211_find_sta(vif, bssid) : NULL;
  if (sta && sta->deflink.he_cap.has_he) {
    const struct ieee80211_link_sta *link = &sta->deflink;
    const struct ieee80211_he_mcs_nss_supp *m = &link->he_cap.he_mcs_nss_supp;
    u8 bw = link->bandwidth;
    u16 map = le16_to_cpu(bw >= IEEE80211_STA_RX_BW_160 ? m->rx_mcs_160 : m->rx_mcs_80);
    for (int n = min_t(int, 2, link->rx_nss ? link->rx_nss : 1); n; --n) {
      u8 code = (map >> (2 * (n - 1))) & 3;
      if (code == 3) continue;
      rate->flags = RATE_INFO_FLAGS_HE_MCS;
      rate->nss = n;
      rate->mcs = 7 + 2 * code;
      rate->he_gi = NL80211_RATE_INFO_HE_GI_0_8;
      rate->bw = bw >= IEEE80211_STA_RX_BW_160 ? RATE_INFO_BW_160 :
                 bw == IEEE80211_STA_RX_BW_80 ? RATE_INFO_BW_80 :
                 bw == IEEE80211_STA_RX_BW_40 ? RATE_INFO_BW_40 : RATE_INFO_BW_20;
      break;
    }
  }
  rcu_read_unlock();
}
""" + old_link_state_head
rate_calc = "  u32 rate = cfg80211_calculate_bitrate(&info.txrate);"
wifi_c_source = replace_once(wifi_c_source, rate_calc,
                             "  opd2404_initial_he_rate(state.bssid, &info.txrate);\n" + rate_calc)
wifi_c_source = replace_once(wifi_c_source, "  static u64 next_signal;", """
  opd2404_country_work();
  static u64 next_signal;""")
# Extend 40-restart's in-place recovery without replacing its PS invalidation.
ps_recovery = "    opd2404_wifi_ps_reset();"
wifi_c_source = replace_once(
    wifi_c_source, ps_recovery,
    ps_recovery + "\n"
    "    __atomic_store_n(&opd2404_wmi_stuck_streak, 0u, __ATOMIC_RELEASE);\n"
    "    WRITE_ONCE(opd2404_wmi_stuck_last_ms, 0ULL);",
)
wifi_c_source = replace_once(
    wifi_c_source,
    "static int g_wmi_stuck;",
    "static int g_wmi_stuck;\n"
    "static unsigned opd2404_wmi_stuck_streak;\n"
    "static u64 opd2404_wmi_stuck_last_ms;\n"
    "void opd2404_wmi_note_send_ok(void);\n"
    "void opd2404_wmi_note_send_ok(void) {\n"
    "  __atomic_store_n(&opd2404_wmi_stuck_streak, 0u, __ATOMIC_RELEASE);\n"
    "  WRITE_ONCE(opd2404_wmi_stuck_last_ms, 0ULL);\n"
    "  __atomic_store_n(&g_wmi_stuck, 0, __ATOMIC_RELEASE);\n"
    "}",
)
wifi_c_source = replace_once(wifi_c_source, "  g_hw = NULL; nw_wifi_buffer_pool_configure(0);", """
  extern void opd2404_awdl_after_remove(void);
  opd2404_awdl_after_remove();
  /* 重建无线设备后仅重放已校验的显式请求，实际限制仍由固件和监管域决定。 */
  __atomic_store_n(&opd2404_country_pending,
                   __atomic_load_n(&opd2404_country_requested, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
  WRITE_ONCE(opd2404_ps_programmed, 0);
  WRITE_ONCE(opd2404_ps_last_err, 0);
  WRITE_ONCE(opd2404_ps_valid, 0);
  WRITE_ONCE(opd2404_awdl_awake, 0);
  __atomic_store_n(&g_wmi_stuck, 0, __ATOMIC_RELEASE);
  WRITE_ONCE(wmi_stuck_cooldown, false);
  wmi_stuck_rearm_at = 0;
  __atomic_store_n(&opd2404_wmi_stuck_streak, 0u, __ATOMIC_RELEASE);
  WRITE_ONCE(opd2404_wmi_stuck_last_ms, 0ULL);
  g_hw = NULL; nw_wifi_buffer_pool_configure(0);""")
if wifi_c_source.count(old_link_state_head) != 1 or wifi_c_source.count(old_link_state_tail) != 1:
    raise SystemExit("Review nw_wifi.c link_state block")
old_pool_cfg = "  nw_wifi_buffer_pool_configure(1024 * 1024);"
new_pool_cfg = "  nw_wifi_buffer_pool_configure(16 * 1024 * 1024);"
old_wmi_rddm = (
    "  ddr_check(ab);\n"
    "  int rddm_rc = mhi_force_rddm_mode(ath12k_pci_priv(ab)->mhi_ctrl);\n"
    '  lx_log(3, "stuck: asking for the RAM dump: %d", rddm_rc);\n'
    "  wmi_stuck_rearm_at = lx_now_ms() + (rddm_rc ? 10000ULL : 15000ULL);"
)
new_wmi_rddm = """  u64 now_stuck = lx_now_ms();
  u64 last_stuck = READ_ONCE(opd2404_wmi_stuck_last_ms);
  if (last_stuck && now_stuck - last_stuck > 30000ULL)
    __atomic_store_n(&opd2404_wmi_stuck_streak, 0u, __ATOMIC_RELEASE);
  WRITE_ONCE(opd2404_wmi_stuck_last_ms, now_stuck);
  unsigned streak = __atomic_add_fetch(&opd2404_wmi_stuck_streak, (unsigned)events, __ATOMIC_ACQ_REL);
  if (streak < 3u) {
    lx_log(3, "stuck: wmi timeout observed (%u/3, skipping forced RDDM)", streak);
    WRITE_ONCE(wmi_stuck_cooldown, false);
    wmi_stuck_rearm_at = 0;
  } else {
    __atomic_store_n(&opd2404_wmi_stuck_streak, 0u, __ATOMIC_RELEASE);
    ddr_check(ab);
    int rddm_rc = mhi_force_rddm_mode(ath12k_pci_priv(ab)->mhi_ctrl);
    lx_log(3, "stuck: asking for the RAM dump after 3 consecutive timeouts: %d", rddm_rc);
    wmi_stuck_rearm_at = lx_now_ms() + (rddm_rc ? 10000ULL : 15000ULL);
  }"""
if wifi_c_source.count(old_pool_cfg) != 1 or wifi_c_source.count(old_wmi_rddm) != 1:
    raise SystemExit("Review nw_wifi.c buffer pool or wmi_stuck block")
board_wifi_c = output / "opd2404" / wifi_c_path.name
board_wifi_c.write_text(
    wifi_c_source.replace(old_link_state_head, new_link_state_head, 1)
                 .replace(old_link_state_tail, new_link_state_tail, 1)
                 .replace(old_pool_cfg, new_pool_cfg, 1)
                 .replace(old_wmi_rddm, new_wmi_rddm, 1)
)
# Capture the actual AKM after the supplicant has selected the AP, while the
# cfg80211 BSS reference still belongs to the association request.
# Build directly on top of `board_control` already patched with all four board patches.
control_source = board_control.read_text()
assoc = "    memcpy(primary->ieee80211_ptr->disconnect_bssid, assoc_request.bss->bssid, ETH_ALEN);"
control_source = replace_once(control_source, assoc, assoc + """
    extern void opd2404_wifi_record_assoc(const struct cfg80211_bss *, u32);
    opd2404_wifi_record_assoc(assoc_request.bss, akm);""")
board_control.write_text(control_source)
replacements = {
    "subprocess.run(['xcrun', '-f', 'clang'], check=True, capture_output=True, text=True).stdout.strip()": repr(str(compiler)),
    "Path(subprocess.run(['brew', '--prefix', 'llvm'], check=True, capture_output=True, text=True).stdout.strip()) / 'bin'": repr(llvm.as_posix()),
}
for original, new in replacements.items():
    if source.count(original) != 1:
        raise SystemExit("Review sheng's wireless build tool selection")
    source = source.replace(original, "Path(" + new + ")" if original.startswith("Path(") else new)
job = "    jobs.append((src, obj, extra))"
if source.count(job) != 1:
    raise SystemExit("Review the Ath12kWifi source selection")
overrides = (
    f"    if src == module / {runtime_path.as_posix()!r}:\n"
    f"        src = Path({str(board_runtime)!r})\n"
    f"    elif src == module / {reg_path.as_posix()!r}:\n"
    f"        src = Path({str(board_reg)!r})\n"
    f"    elif src == module / {mac_path.as_posix()!r}:\n"
    f"        src = Path({str(board_mac)!r})\n"
    f"    elif src == module / {wmi_path.as_posix()!r}:\n"
    f"        src = Path({str(board_wmi)!r})\n"
    f"    elif src == module / {dp_peer_path.as_posix()!r}:\n"
    f"        src = Path({str(board_dp_peer)!r})\n"
    f"    elif src == module / {dp_rx_path.as_posix()!r}:\n"
    f"        src = Path({str(board_dp_rx)!r})\n"
    f"    elif src == module / {peer_path.as_posix()!r}:\n"
    f"        src = Path({str(board_peer)!r})\n"
    f"    elif src == module / {endpoint_path.as_posix()!r}:\n"
    f"        src = Path({str(board_endpoint)!r})\n"
    f"    elif src == module / {control_path.as_posix()!r}:\n"
    f"        src = Path({str(board_control)!r})\n"
    f"    elif src == module / {mainline_path.as_posix()!r}:\n"
    f"        src = Path({str(board_mainline)!r})\n"
    f"    elif src == module / {mhi_path.as_posix()!r}:\n"
    f"        src = Path({str(board_mhi)!r})\n"
    f"    elif src == module / {wifi_c_path.as_posix()!r}:\n"
    f"        src = Path({str(board_wifi_c)!r})\n"
)
source = source.replace(job, overrides + job)
source = replace_once(
    source,
    "'-I', str(module / 'shim/include')",
    f"'-I', {str(output / 'opd2404')!r}, '-I', str(module / 'shim/include')",
)
source = replace_once(
    source,
    "command = [clang, '-c', *extra, *flags,",
    f"command = [clang, '-c', '-I', {str(output / 'opd2404')!r}, *extra, *flags,",
)
source = replace_once(
    source,
    "jobs = []",
    f"flags += ['-I', {str(root / 'package')!r}, '-DDP_RXDMA_BUF_RING_SIZE=4096', '-DDP_RX_MAC_BUF_RING_SIZE=2048']\njobs = []",
)
board_symbols = (
    '_nw_wifi_set_platform', '_nw_wifi_restarts', '_nw_wifi_power_save', '_nw_wifi_power_save_state',
    '_opd2404_ath12k_awdl_start', '_opd2404_ath12k_awdl_stop',
    '_opd2404_ath12k_awdl_peer', '_opd2404_ath12k_awdl_tx', '_opd2404_ath12k_awdl_tsf',
    '_opd2404_ath12k_awdl_rx', '_opd2404_wifi_get_ps', '_opd2404_wifi_assoc_info',
    '_opd2404_wifi_phy_info', '_opd2404_wifi_phy_gi', '_opd2404_wifi_supported_freqs',
    '_opd2404_wifi_set_country', '_opd2404_wifi_disconnect_settled', '_opd2404_wifi_radio_state',
    '_opd2404_wifi_join', '_opd2404_wifi_scan', '_opd2404_wifi_abort_scan',
    '_opd2404_wifi_observe_requests', '_opd2404_wifi_control_ready', '_opd2404_wifi_adopt_control',
    '_opd2404_wifi_observe_output', '_opd2404_wifi_clear_cache', '_opd2404_wifi_bss_page',
    '_opd2404_wifi_phy_reset', '_opd2404_wifi_country',
    '_opd2404_wifi_wow_fw_probe', '_opd2404_wifi_wow_suspend', '_opd2404_wifi_wow_resume',
    '_opd2404_wifi_wow_isolate_ep',
)
source = replace_once(source, "keep.add('_nw_wifi_set_platform')", f"keep.update({board_symbols!r})")
os.environ.update(UNIXNU_XNU_ARCH="arm64e", UNIXNU_IOS_VERSION="27.0", UNIXNU_TOOLCHAIN=str(prefix))
sys.path.insert(0, str(root / "sources/UniXNU/scripts"))
sys.argv = [str(recipe), str(module), str(output)]
exec(compile(source, str(recipe), "exec"), {"__name__": "__main__", "__file__": str(recipe)})
