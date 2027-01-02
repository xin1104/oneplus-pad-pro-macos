// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 (SM8650 + WCN7850) ath12k WoW / Keep-Link firmware bridge.
// Included into nw_wifi.c by scripts/build_pad_ath12k.py.
#define OPD2404_WIFI_WOW_BRIDGE_ONLY
#include "PadWifiWow.h"
#undef OPD2404_WIFI_WOW_BRIDGE_ONLY
#include "hif.h"
#include "mac.h"

int opd2404_wifi_wow_fw_probe(struct opd2404_wifi_wow_fw_caps *out) {
  if (!out) return -EINVAL;
  memset(out, 0, sizeof(*out));
  if (!g_hw || !g_hw->priv) return -ENODEV;
  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);
  if (!ar || !ar->ab) return -ENODEV;
  struct ath12k_base *ab = ar->ab;
  struct ath12k_pci *ab_pci = ath12k_pci_priv(ab);
  out->wmi_wow_supported = test_bit(WMI_TLV_SERVICE_WOW, ab->wmi_ab.svc_map);
  out->hw_supports_suspend = ab->hw_params && ab->hw_params->supports_suspend;
#ifdef CONFIG_PM
  out->wow_compiled = true;
#else
  out->wow_compiled = false;
#endif
  if (ab_pci && ab_pci->mhi_ctrl) {
    out->mhi_state = (uint32_t)ab_pci->mhi_ctrl->dev_state;
    out->mhi_ee = (uint32_t)ab_pci->mhi_ctrl->ee;
  }
  const unsigned words = ARRAY_SIZE(ab->wmi_ab.svc_map);
  out->svc_words_count = words;
  for (unsigned i = 0; i < words && i < OPD2404_WIFI_WOW_SVC_WORDS; ++i) {
    out->svc_map[i] = (uint64_t)ab->wmi_ab.svc_map[i];
  }
  out->valid = true;
  return 0;
}

static struct ath12k_link_vif *opd2404_find_sta_arvif(struct ath12k *ar) {
  struct ath12k_link_vif *arvif;
  list_for_each_entry(arvif, &ar->arvifs, list) {
    if (arvif == &arvif->ahvif->deflink &&
        arvif->ahvif->vdev_type == WMI_VDEV_TYPE_STA &&
        arvif->is_up)
      return arvif;
  }
  return NULL;
}

static void opd2404_wow_toggle_events(struct ath12k *ar, u32 vdev_id,
                                      bool arm_magic, bool arm_pattern, u32 enable) {
  static const enum wmi_wow_wakeup_event base_events[] = {
    WOW_DEAUTH_RECVD_EVENT,
    WOW_DISASSOC_RECVD_EVENT,
    WOW_BMISS_EVENT,
    WOW_GTK_ERR_EVENT,
    WOW_EAPOL_RECVD_EVENT,
  };
  for (unsigned i = 0; i < ARRAY_SIZE(base_events); ++i)
    (void)ath12k_wmi_wow_add_wakeup_event(ar, vdev_id, base_events[i], enable);
  if (arm_magic)
    (void)ath12k_wmi_wow_add_wakeup_event(ar, vdev_id, WOW_MAGIC_PKT_RECVD_EVENT, enable);
  if (arm_pattern)
    (void)ath12k_wmi_wow_add_wakeup_event(ar, vdev_id, WOW_PATTERN_MATCH_EVENT, enable);
}

static bool opd2404_wow_has_ipv4(const uint8_t ipv4[4]) {
  return ipv4 && (ipv4[0] | ipv4[1] | ipv4[2] | ipv4[3]) != 0;
}

static bool opd2404_wow_set_patterns(struct ath12k *ar, u32 vdev_id,
                                     const uint8_t ipv4[4], bool enable) {
  if (!enable) {
    (void)ath12k_wmi_wow_del_pattern(ar, vdev_id, 0);
    (void)ath12k_wmi_wow_del_pattern(ar, vdev_id, 1);
    return true;
  }
  if (!opd2404_wow_has_ipv4(ipv4)) return false;
  /* Ethernet offset 12 is EtherType (0x0800); Native Wi-Fi decap prepends 24B 802.11 + 6B LLC/SNAP = 30. */
  const bool native_wifi = (ar->ab->wow.wmi_conf_rx_decap_mode == ATH12K_HW_TXRX_NATIVE_WIFI);
  const int eth_ofs = native_wifi ? 30 : 12;
  /* Pattern 0: ICMP Echo Request (type=8) to our IPv4. */
  u8 p0[24] = {};
  u8 m0[24] = {};
  p0[0] = 0x08; p0[1] = 0x00; m0[0] = 0xff; m0[1] = 0xff;
  p0[11] = 0x01; m0[11] = 0xff;
  memcpy(p0 + 18, ipv4, 4); memset(m0 + 18, 0xff, 4);
  p0[22] = 0x08; m0[22] = 0xff;
  int rc0 = ath12k_wmi_wow_add_pattern(ar, vdev_id, 0, p0, m0, 23, eth_ofs);
  /* Pattern 1: TCP to port 22 (SSH remote wake) to our IPv4 (opt-in via OPD2404_WOW_F_ARM_PATTERN). */
  u8 p1[28] = {};
  u8 m1[28] = {};
  p1[0] = 0x08; p1[1] = 0x00; m1[0] = 0xff; m1[1] = 0xff;
  p1[11] = 0x06; m1[11] = 0xff;
  memcpy(p1 + 18, ipv4, 4); memset(m1 + 18, 0xff, 4);
  p1[24] = 0x00; p1[25] = 0x16; m1[24] = 0xff; m1[25] = 0xff;
  int rc1 = ath12k_wmi_wow_add_pattern(ar, vdev_id, 1, p1, m1, 26, eth_ofs);
  lx_log(4, "wow: patterns decap=%u ofs=%d ip=%u.%u.%u.%u p0=%d p1=%d",
         (unsigned)ar->ab->wow.wmi_conf_rx_decap_mode, eth_ofs,
         ipv4[0], ipv4[1], ipv4[2], ipv4[3], rc0, rc1);
  return (rc0 == 0 || rc1 == 0);
}

static void opd2404_wow_set_arp(struct ath12k *ar, struct ath12k_link_vif *arvif,
                                const uint8_t ipv4[4], bool enable) {
  if (!arvif || !arvif->ahvif || !arvif->ahvif->vif) return;
  if (enable && !opd2404_wow_has_ipv4(ipv4)) return;
  struct wmi_arp_ns_offload_arg *offload = kzalloc(sizeof(*offload), GFP_KERNEL);
  if (!offload) return;
  memcpy(offload->mac_addr, arvif->ahvif->vif->addr, ETH_ALEN);
  if (enable) {
    memcpy(offload->ipv4_addr[0], ipv4, 4);
    offload->ipv4_count = 1;
  }
  int rc = ath12k_wmi_arp_ns_offload(ar, arvif, offload, enable);
  if (enable)
    lx_log(4, "wow: arp offload enable=1 ip=%u.%u.%u.%u rc=%d",
           ipv4[0], ipv4[1], ipv4[2], ipv4[3], rc);
  else if (rc)
    lx_log(4, "wow: arp offload enable=0 rc=%d", rc);
  kfree(offload);
}

static void opd2404_wow_set_keepalive(struct ath12k *ar, u32 vdev_id, bool enable) {
  struct wmi_sta_keepalive_arg arg = {};
  arg.vdev_id = vdev_id;
  arg.enabled = enable ? 1u : 0u;
  arg.method = WMI_STA_KEEPALIVE_METHOD_NULL_FRAME;
  arg.interval = enable ? WMI_STA_KEEPALIVE_INTERVAL_DEFAULT : WMI_STA_KEEPALIVE_INTERVAL_DISABLE;
  int rc = ath12k_wmi_sta_keepalive(ar, &arg);
  if (rc) lx_log(4, "wow: sta keepalive enable=%d rc=%d", enable ? 1 : 0, rc);
}

static void opd2404_wow_disarm_wmi(struct ath12k *ar, struct ath12k_link_vif *arvif,
                                   uint32_t flags, bool disarm_patterns) {
  if (!arvif) return;
  if (flags & OPD2404_WOW_F_KEEPALIVE) opd2404_wow_set_keepalive(ar, arvif->vdev_id, false);
  if (flags & OPD2404_WOW_F_ARP_OFFLOAD) opd2404_wow_set_arp(ar, arvif, NULL, false);
  opd2404_wow_toggle_events(ar, arvif->vdev_id,
                            (flags & OPD2404_WOW_F_ARM_MAGIC) != 0,
                            disarm_patterns, 0u);
  if (disarm_patterns) (void)opd2404_wow_set_patterns(ar, arvif->vdev_id, NULL, false);
}

static int opd2404_wow_send_enable(struct ath12k *ar) {
  struct ath12k_base *ab = ar->ab;
  clear_bit(ATH12K_FLAG_HTC_SUSPEND_COMPLETE, &ab->dev_flags);
  for (int i = 0; i < ATH12K_WOW_RETRY_NUM; ++i) {
    reinit_completion(&ab->htc_suspend);
    int ret = ath12k_wmi_wow_enable(ar);
    if (ret) return ret;
    if (!wait_for_completion_timeout(&ab->htc_suspend, 3 * HZ)) return -ETIMEDOUT;
    if (test_bit(ATH12K_FLAG_HTC_SUSPEND_COMPLETE, &ab->dev_flags)) return 0;
    lx_delay_ms(ATH12K_WOW_RETRY_WAIT_MS);
  }
  return -ETIMEDOUT;
}

static int opd2404_wow_send_wakeup(struct ath12k *ar) {
  struct ath12k_base *ab = ar->ab;
  reinit_completion(&ab->wow.wakeup_completed);
  int ret = ath12k_wmi_wow_host_wakeup_ind(ar);
  if (ret) return ret;
  if (!wait_for_completion_timeout(&ab->wow.wakeup_completed, 3 * HZ)) return -ETIMEDOUT;
  return 0;
}

int opd2404_wifi_wow_suspend(uint32_t flags, const uint8_t ipv4[4]) {
  if (!g_hw || !g_hw->priv) return -ENODEV;
  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);
  if (!ar || !ar->ab) return -ENODEV;
  struct ath12k_base *ab = ar->ab;
  struct ath12k_pci *ab_pci = ath12k_pci_priv(ab);
  if (!ab_pci || !ab_pci->mhi_ctrl) return -ENODEV;

  struct ath12k_link_vif *arvif = opd2404_find_sta_arvif(ar);
  bool wmi_armed = false;
  bool hif_quiesced = false;
  bool patterns_armed = false;
  int ret = 0;

  /* Drain in-flight TX frames before WMI_WOW_ENABLE / mhi_pm_suspend (mirrors
   * upstream ath12k_wow_op_suspend) so active traffic does not cause -ETIMEDOUT. */
  ret = ath12k_mac_wait_tx_complete(ar);
  if (ret) {
    lx_log(4, "wow: tx drain failed rc=%d", ret);
    return ret;
  }

  if (flags & OPD2404_WOW_F_ENABLE_WMI) {
    if (!arvif) return -ENETDOWN;
    if (flags & OPD2404_WOW_F_ARM_PATTERN)
      patterns_armed = opd2404_wow_set_patterns(ar, arvif->vdev_id, ipv4, true);
    opd2404_wow_toggle_events(ar, arvif->vdev_id,
                              (flags & OPD2404_WOW_F_ARM_MAGIC) != 0,
                              patterns_armed, 1u);
    if (flags & OPD2404_WOW_F_ARP_OFFLOAD) opd2404_wow_set_arp(ar, arvif, ipv4, true);
    if (flags & OPD2404_WOW_F_KEEPALIVE) opd2404_wow_set_keepalive(ar, arvif->vdev_id, true);
    ret = opd2404_wow_send_enable(ar);
    if (ret) {
      lx_log(3, "wow: WMI_WOW_ENABLE failed rc=%d", ret);
      goto err_cleanup;
    }
    wmi_armed = true;
  }
  if (flags & OPD2404_WOW_F_QUIESCE_HIF) {
    ath12k_hif_irq_disable(ab);
    ath12k_hif_ce_irq_disable(ab);
    hif_quiesced = true;
  }
  ret = mhi_pm_suspend(ab_pci->mhi_ctrl);
  if (ret) {
    lx_log(3, "wow: mhi_pm_suspend failed rc=%d", ret);
    goto err_cleanup;
  }
  return 0;

err_cleanup:
  if (hif_quiesced) {
    ath12k_hif_ce_irq_enable(ab);
    ath12k_hif_irq_enable(ab);
  }
  if (wmi_armed) (void)opd2404_wow_send_wakeup(ar);
  if (flags & OPD2404_WOW_F_ENABLE_WMI)
    opd2404_wow_disarm_wmi(ar, arvif, flags, patterns_armed);
  return ret;
}

int opd2404_wifi_wow_resume(uint32_t flags) {
  if (!g_hw || !g_hw->priv) return -ENODEV;
  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);
  if (!ar || !ar->ab) return -ENODEV;
  struct ath12k_base *ab = ar->ab;
  struct ath12k_pci *ab_pci = ath12k_pci_priv(ab);
  if (!ab_pci || !ab_pci->mhi_ctrl) return -ENODEV;

  int ret = mhi_pm_resume(ab_pci->mhi_ctrl);
  if (ret) {
    lx_log(3, "wow: mhi_pm_resume failed rc=%d", ret);
    return ret;
  }
  if (flags & OPD2404_WOW_F_QUIESCE_HIF) {
    ath12k_hif_ce_irq_enable(ab);
    ath12k_hif_irq_enable(ab);
  }
  if (flags & OPD2404_WOW_F_ENABLE_WMI) {
    ret = opd2404_wow_send_wakeup(ar);
    if (ret) {
      lx_log(3, "wow: WMI_WOW_HOSTWAKEUP failed rc=%d", ret);
      return ret;
    }
    opd2404_wow_disarm_wmi(ar, opd2404_find_sta_arvif(ar), flags,
                           (flags & OPD2404_WOW_F_ARM_PATTERN) != 0);
  }
  return 0;
}

void opd2404_wifi_wow_isolate_ep(void) {
  if (!g_hw || !g_hw->priv) return;
  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);
  if (!ar || !ar->ab) return;
  struct ath12k_base *ab = ar->ab;
  struct ath12k_pci *ab_pci = ath12k_pci_priv(ab);
  /* Mark firmware/PCI link dead before software-only nw_wifi_stop() so
   * ath12k_mac_op_stop(), ath12k_pci_stop(), and ath12k_pci_power_down()
   * perform zero EP BAR0 MMIO while the endpoint may still be in D3hot. */
  set_bit(ATH12K_FLAG_CRASH_FLUSH, &ab->dev_flags);
  set_bit(ATH12K_FLAG_UNREGISTERING, &ab->dev_flags);
  if (ab_pci) clear_bit(ATH12K_PCI_FLAG_INIT_DONE, &ab_pci->flags);
  lx_log(3, "wow: isolated unreachable/D3hot EP before software-only teardown");
}
