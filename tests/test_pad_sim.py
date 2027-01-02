# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host characterizations. Reproducing an exposure is not acceptance of the device."""
import unittest

from tools.pad_sim import display, power
from tools.pad_sim.run import run_all


class Timing(unittest.TestCase):
    def test_every_missed_stage(self):
        keys = ("request", "start", "submit", "done", "handoff", "latch")
        for i, reason in enumerate(("app", "dispatch", "composition", "gpu", "handoff", "display", "on_time")):
            f = {key: idx for idx, key in enumerate(keys)}
            f.update(requested=True, edge=10)
            for key in keys[i:]:
                f[key] += 20
            self.assertEqual(display.classify(f), reason)

    def test_no_false_attribution(self):
        self.assertEqual(display.classify({"requested":False}), "no_request")
        self.assertEqual(display.classify({"requested":True, "done":3}), "unknown")
        with self.assertRaises(ValueError):
            display.classify(dict(requested=True, request=0, start=1, submit=3, done=2,
                                  handoff=4, latch=5, edge=6))

    def test_frame_boundaries_and_previous_callback(self):
        raw = ("frame 0 0 100 0 0 0 11 1 110\nframe 1 0 12 0 0 0 1 12 14\n"
               "frame 2 0 50 0 0 0 1 1 55\npresent hz=120 frames=3 wall=0.2 errors=0\n")
        stats = display.frame_stats(raw)
        self.assertEqual((stats["intervals"], stats["long"], stats["acquire_ge_80pct"]), (1,1,1))
        self.assertEqual((stats["previous_callback_over_period"], stats["previous_gpu_over_period"]), (1,0))
        for bad in ("",raw.replace("frame 1", "frame 2"),raw.replace(" 12 ", " nan "),
                    raw.replace("frames=3","frames=4"),raw.replace("errors=0","errors=1")):
            with self.assertRaises(ValueError):
                display.frame_stats(bad)

    def test_stale_orientation_and_lost_notification(self):
        r = power.usb(["notify2","notify1","resume","rescan","notify2"], True)
        self.assertEqual(r, dict(early=0, acks=3, writes=[2,3], pending=None))
        with self.assertRaises(ValueError):
            power.usb(["rescan","resume"], True)

    def test_timing_pressure_is_a_hypothesis(self):
        cases = display.synthetic()
        self.assertEqual(cases["0"]["rotate"]["panel"]["on_time"], cases["0"]["guarded"]["panel"]["on_time"])
        for policies in cases.values():
            self.assertEqual(policies["guarded"]["panel"]["hot_prime"], 0)
            self.assertEqual(policies["pin"]["panel"]["hot_prime"], 288)
            self.assertEqual(policies["guarded"]["dp"], policies["rotate"]["dp"])
        self.assertLess(cases["500"]["rotate"]["panel"]["on_time"], cases["500"]["guarded"]["panel"]["on_time"])


class NativeProbes(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.result = run_all()

    def test_aggregate_and_sleep_tables(self):
        s = self.result["sleep"]
        self.assertEqual((s["active_retained"], s["dpu_preserved"], s["tcs_invalidated"], s["cam_released"]),
                         (5, 256, 2, 5))

    def test_gpu_cancellation(self):
        s = self.result["sleep"]
        self.assertEqual((s["gpu_ready"], s["failed_gpu_latched"], s["rollback_latched"]), (1, 0, 0))
        self.assertEqual((s["resume_stuck_success"], s["resume_wait_ms"], s["oob_errors"], s["parks"]),
                         (0, 200, 0, 1))

    def test_readback_detects_silent_write_loss(self):
        s = self.result["sleep"]
        self.assertEqual((s["gbif_silent_writes"], s["gbif_full_check_detected"]), (0, 5))

    def test_glink_and_wake(self):
        s = self.result["sleep"]
        self.assertEqual((s["glink_paused"], s["paused_tx"], s["charger_cycles"]), (2, 0, 3))
        self.assertEqual((s["pm_matrix"], s["wait"], s["collapse"], s["model_veto"], s["unpark"]),
                         (1024, 2, 1, 0, 4))
        self.assertEqual((s["pm_order_errors"], s["pm_veto_errors"], s["ungated_restore"]), (0, 0, 0))
        self.assertEqual((s["usb_early"], s["usb_epoch"], s["alt_deliveries"], s["restore_failures"]),
                         (0, 2, 2, 2))
        self.assertEqual((s["wake_unblank_ok"], s["hpd_low_high_ok"], s["ucsi_recover"]), (2, 1, 1))

    def test_model_orders(self):
        s = self.result["power_model"]
        self.assertEqual((s["orders"],s["eager_early_orders"],s["guarded_early_orders"]), (72,42,0))
        self.assertEqual((s["stop_cases"],s["admitted"],s["rollback_residue"]), (144,8,0))

    def test_reassembly_and_queue_capacity(self):
        a = self.result["awdl"]
        self.assertEqual((a["cases"],a["delivered_pairs"],a["htc_pairs"]), (120,120,120))
        self.assertEqual((a["claimed"],a["queued"],a["overflow"]), (32,32,1))
        self.assertEqual(a["large_subframes"],3)

    def test_dp_mode_change_and_completion(self):
        a = self.result["dp"]
        self.assertEqual((a["idle_active"], a["switched"], a["timeout_veto"]), (0, 480, 240))
        self.assertEqual((a["done_events"], a["accepted"], a["tdm_veto"]), (7, 4, 1))

    def test_wifi_msi_noc_and_gdsc_matrix(self):
        w = self.result["wifi"]
        self.assertEqual((w["gdsc_accepted"], w["gdsc_rejected"], w["clock_blocks"], w["wifi_cycles"]),
                         (1, 15, 7, 120))
        self.assertEqual((w["noc_faults"], w["spi_order_violations"], w["bt_preserved"],
                          w["drain_timeout_vetoed"], w["wow_clear_guarded"]), (0, 0, 1, 1, 1))

    def test_staleness_and_partial_frames(self):
        c = self.result["camera"]
        self.assertEqual([c[str(i)]["address_delay_stale"] for i in range(3)], [0,63,1])
        self.assertEqual([c[str(i)]["content_delay_stale"] for i in range(3)], [0,63,62])
        for run in c.values():
            self.assertEqual((run["torn"], run["partial_carry"]), (0, 0))
            self.assertEqual(run["last_row_mismatch"], run["address_delay_stale"])
            for key in ("switch_fresh", "idle_reopen_fresh", "reuse_fresh", "abort_fresh",
                        "suspend_fresh", "timeout_clean", "grab_cancel", "gate_cancel",
                        "unrelated_kept", "pipe_change_fresh", "close_cancel", "suspend_cancel",
                        "req_reuse", "launch_clean"):
                self.assertEqual(run[key], 1, key)


if __name__ == "__main__":
    unittest.main()
