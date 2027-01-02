# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline regressions for the stock-to-v2 and v2-to-stock boundaries."""

from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import Mock, patch

from installer import baseline, device_firmware, executor, host, layout, root_policy, tablet_setup
from installer.state import save_json
from tests import synthetic_fixtures as fixtures
from tests.test_boot_v2_and_device_firmware import _make_fdt
from tests.test_installer_transactions import MemoryDevice


class InstallGuardrails(unittest.TestCase):
    def test_project_encodings_consensus_and_missing_project(self):
        for raw in (struct.pack(">I", 23926), b"23926", b"23926\0"):
            props = {"oplus,project-id": raw}
            self.assertEqual(device_firmware.resolve_project("pad.project_id=23926", props), "23926")
            with self.assertRaises(ValueError):
                device_firmware.resolve_project("androidboot.prjname=18000", props)
        self.assertIsNone(device_firmware.resolve_project("", {}))
        score = device_firmware.score_nt36532_candidate_path(
            "/odm/firmware/tp/23926/FW_NT36532_CSOT.bin", "23926", project_explicit=False)
        self.assertEqual(score[0], 2)

    def test_touch_candidates_consider_ancestors_and_reject_ambiguity(self):
        one = fixtures.make_valid_nt36532_fw(seed=1)
        two = fixtures.make_valid_nt36532_fw(seed=2)
        nodes = [("/bus/nt36532", {"firmware-data-0": one}),
                 ("/bus", {"status": b"disabled\0"}), ("/nt36532", {"firmware-data-0": two})]
        with patch.object(device_firmware, "_iter_fdt_nodes", return_value=nodes):
            self.assertEqual(device_firmware._extract_nt36532_from_fdt(b"fixture"), two)
            nodes[1][1].clear()
            for _ in range(2):
                with self.assertRaises(device_firmware.TouchConflict):
                    device_firmware.extract_nt36532_from_dtbo(b"", live_fdt_bytes=b"fixture")
                nodes.reverse()

    def test_display_profile_checks_enabled_aliases(self):
        nodes = [("/soc/display-controller@ae00000", {"qcom,sde-ubwc-swizzle": struct.pack(">I", 4)})]
        with patch.object(device_firmware, "_iter_fdt_nodes", return_value=nodes):
            with self.assertRaisesRegex(ValueError, "swizzle"):
                device_firmware.verify_display_profile(b"fixture")
            nodes.append(("/soc", {"status": b"disabled\0"}))
            device_firmware.verify_display_profile(b"fixture")

    def test_firmware_receipt_covers_probe_and_vpu(self):
        blobs = dict.fromkeys(device_firmware.REQUIRED_ADT, b"test")
        wifi = {key: key.encode() for key in device_firmware.WIFI_FIRMWARE}
        values = {device_firmware.firmware_digest(blobs, wifi)}
        for name in (*device_firmware.REQUIRED_ADT, "opd2404-nt36532-probe-fw"):
            values.add(device_firmware.firmware_digest(blobs | {name: b"changed"}, wifi))
        values.add(device_firmware.firmware_digest(blobs, wifi, b"video"))
        self.assertEqual(len(values), len(blobs) + 3)

    def test_reboot_holds_are_independent(self):
        from installer import boot_slot
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with patch.object(boot_slot, "HOLD_PATH", root / "boot-hold"):
                pending = root / boot_slot.UNDO_DIR
                pending.mkdir()
                lock = root / boot_slot.RELOCK
                lock.touch()
                boot_slot.HOLD_PATH.touch()
                for path in (pending, boot_slot.HOLD_PATH, lock):
                    with self.assertRaises(boot_slot.BootSlotDamagedError):
                        boot_slot.check_restart(root)
                    if path.is_dir():
                        path.rmdir()
                    else:
                        path.unlink()
                boot_slot.check_restart(root)

    def test_staged_kit_does_not_fall_back_to_host(self):
        from installer import assemble
        with tempfile.TemporaryDirectory() as tmp:
            kit = Path(tmp) / "kernel/prelink/kits/XnuPrelink"
            kit.mkdir(parents=True)
            (kit / "fileset_segmented.py").write_text("pass\n")
            with self.assertRaisesRegex(ValueError, "emit_prelink"):
                assemble.validate_prelink_inputs(Path(tmp))

    def test_missing_command_and_symlink_loop(self):
        from tools import build_installer_img as image
        files = {"bin": (0o040755, 0), "bin/sh": (0o120777, 2), "bin/busybox": (0o100755, 1)}
        self.assertEqual(image._resolve_command(files, {"bin/sh": b"busybox"}, "bin/sh"), "bin/busybox")
        self.assertIsNone(image._resolve_command(files, {"bin/sh": b"missing"}, "bin/sh"))
        with self.assertRaises(ValueError):
            image._resolve_command(files, {"bin/sh": b"sh"}, "bin/sh")

    def test_policy_structure_and_external_tables(self):
        with tempfile.TemporaryDirectory() as tmp:
            policy = Path(tmp) / "root-policies.bin"
            valid = fixtures.make_root_policy(external_dir=policy.parent)
            policy.write_bytes(valid)
            kernel = policy.parent / "mach.native"
            kernel.write_bytes(bytes(root_policy.MIB - 2) + fixtures.make_policy_anchor())
            self.assertEqual(len(root_policy.load(policy, kernel=kernel)), 6)
            corrupted = bytearray(valid)
            corrupted[80 + 160] ^= 1
            policy.write_bytes(corrupted)
            with self.assertRaisesRegex(ValueError, "签名"):
                root_policy.load(policy, kernel=kernel)
            policy.write_bytes(valid)
            kernel.write_bytes(b"different kernel")
            with self.assertRaisesRegex(ValueError, "公钥"):
                root_policy.load(policy, kernel=kernel)
            for pos in (8, 16, 24, 32, 40, 80, 88, 92, 104, 120, 136):
                changed = bytearray(valid)
                changed[pos] ^= 1
                with self.subTest(pos=pos), self.assertRaises(ValueError):
                    root_policy.inspect_bundle(changed)
            for invalid in (valid[:-1], valid + b"x", b"VROOTB01" + bytes(16) + struct.pack("<Q", 32)):
                with self.assertRaises(ValueError):
                    root_policy.inspect_bundle(invalid)
            (policy.parent / "App.vroot").write_bytes(bytes(32))
            with self.assertRaises(ValueError):
                root_policy.load(policy)

    def test_mixed_tables_need_matching_export_and_explicit_execution(self):
        with tempfile.TemporaryDirectory() as tmp:
            device = MemoryDevice()
            stock = executor._parse(device.info, device.raw)
            v2 = tablet_setup.plan_install_layout(stock, android_gib=64)
            runtime = tablet_setup.TabletRuntime()
            runtime.session = True
            runtime.backup = Path(tmp)
            runtime.slot = "a"
            runtime.device = device.info
            executor._backup(device, runtime.backup, device.info, stock, None)
            for action, before, after in (("install", stock, v2), ("restore", v2, stock)):
                if action == "restore":
                    device.info.update(ota_snapshot_unknown=True, ota_unknown_reason="metadata_blank")
                runtime.action, runtime.before, runtime.after = action, before, after
                record = runtime.recovery_index() | {"stages": ["backup_verified"]}
                device.raw = before.primary, after.backup
                for change in ({"slot": "b"}, {"serial": "other"}, {"stages": []},
                               {"planned_gpt": "other"}, {"v2_esp_lba": 2048}):
                    with self.subTest(change=change), self.assertRaises(ValueError):
                        executor._external_gpt_plan(device, runtime.backup, record | change)
                save_json(runtime.backup / "transaction.json", record)
                executor.cmd_recover_gpt(device, dict(backup=tmp))
                self.assertEqual(device.raw, (before.primary, after.backup))
                executor.cmd_recover_gpt(device, dict(backup=tmp, execute=True))
                self.assertEqual(device.raw, executor._raw(after))
                with self.assertRaises(ValueError):
                    executor._external_gpt_plan(device, runtime.backup, record)

    def test_notification_failure_never_splits_local_tables(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(tablet_setup, "RUN", Path(tmp)), \
                patch.object(tablet_setup, "DISK", Path(tmp) / "disk"):
            device = MemoryDevice()
            before = executor._parse(device.info, device.raw)
            after = tablet_setup.plan_install_layout(before, android_gib=64)
            for old, new in ((before, after), (after, before)):
                for name in ("backup_writing", "backup_verified", "primary_writing", "primary_verified"):
                    runtime = tablet_setup.TabletRuntime()
                    runtime.before, runtime.after = old, new
                    runtime.disk.gpt_progress = runtime._record_stage
                    runtime.disk.refresh = Mock()

                    def sink(stage):
                        if stage == "gpt_" + name:
                            raise BrokenPipeError()

                    runtime.stage_sink = sink
                    tablet_setup.DISK.write_bytes(old.primary + bytes(4096) + old.backup)
                    executor._apply(runtime.disk, old, new)
                    runtime.disk.refresh.assert_called_once_with(new)
                    self.assertTrue(runtime.progress_lost)
                    self.assertEqual(runtime.disk.read_gpt(), executor._raw(new))

    def test_unknown_snapshot_is_not_a_restore_receipt(self):
        for reason in ("metadata_blank", "root_unavailable"):
            report = f"meta_err:{reason}\nprobe_done:1"
            self.assertEqual(host.inspect_android_ota_detailed({}, lambda cmd: report, ""),
                             (False, True, "probe_malformed"))
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            device = root / "dm-7"
            (device / "dm").mkdir(parents=True)
            (device / "holders").mkdir()
            (device / "holders/dm-8").touch()
            name = device / "dm/name"
            name.write_text("vendor_b-COW")
            self.assertEqual(tablet_setup.inspect_tablet_ota_snapshot_detailed(
                mapper_dir=None, sys_block=root), (True, False, ""))
            name.unlink()
            self.assertEqual(tablet_setup.inspect_tablet_ota_snapshot_detailed(
                mapper_dir=None, sys_block=root), (False, True, "dm_probe_failed"))

    def test_recovery_rejects_shifted_node_before_probe(self):
        table = layout.parse_gpt(*layout.build_synthetic_gpt(userdata_index=15), 60_817_408)
        # This geometry test needs neither a private identity file nor a USB probe.
        with patch.object(host.pad_device_identity, "load_identity", return_value={}), \
                patch.object(host.pad_device_identity, "discover_usb_serials",
                             side_effect=AssertionError("unexpected hardware discovery")):
            transport = host.HostTransport("offline")
        transport.require_recovery = Mock()
        transport._check_target = Mock(return_value="/dev/block/sda15")
        transport._text = Mock(return_value=str(table.userdata.first_lba * 8 + 8))
        transport._shell = Mock(side_effect=AssertionError("unexpected shell operation"))
        with self.assertRaisesRegex(RuntimeError, "范围"):
            transport.shrink(table, 64 * layout.GIB)
        transport._shell.assert_not_called()

    def test_explicit_board_and_version_conflicts(self):
        for path in ("999999/FW_NT36532.bin", "FW_NT36532_PRJ99999.img", "FW_NT36532_99999_CSOT.img"):
            self.assertEqual(device_firmware.score_nt36532_candidate_path(path, "23926")[0], 2)
            self.assertEqual(device_firmware.score_nt36532_candidate_path(path, "23927")[0], 2)
        # 国行量产版 OPD2404 / OP5D77L1 (23927 / 0x5D77) 与海外量产版 OPD2403 (23976 / 23978)
        for retail_prj in ("23927", "5D77", "0x5d77", "23976", "23978"):
            norm = baseline.normalize_project_id(retail_prj)
            self.assertIn(norm, baseline.CFG["supported_project_ids"])
            hw = baseline.android_hardware({
                "ro.product.model": "ossi",
                "ro.product.vendor.model": "OPD2404",
                "ro.boot.prjname": retail_prj,
                "ro.separate.soft": norm,
                "ro.soc.model": "SM8650",
            })
            self.assertEqual(hw["project_id"], norm)
            self.assertEqual(hw["model"], "OPD2404")
            shared_score = device_firmware.score_nt36532_candidate_path(
                "/odm/firmware/tp/23926/FW_NT36532_HUAXING.img", retail_prj, project_explicit=True
            )
            exact_score = device_firmware.score_nt36532_candidate_path(
                f"/odm/firmware/tp/{norm}/FW_NT36532_HUAXING.img", retail_prj, project_explicit=True
            )
            generic_score = device_firmware.score_nt36532_candidate_path(
                "/odm/firmware/tp/FW_NT36532_HUAXING.img", retail_prj, project_explicit=True
            )
            self.assertLess(exact_score[0], shared_score[0])
            self.assertLess(shared_score[0], generic_score[0])
            self.assertLess(shared_score[0], 2)

        # 同目录存在原厂主固件 FW_NT36532_HUAXING.img、CSOT 变体、MP/老化测试固件与备份文件时必须唯一命中生产主固件
        prod_fw = bytearray(fixtures.make_valid_nt36532_fw(seed=10))
        prod_fw[-16:-14] = b"\x91\x5f"
        mp_fw = bytearray(fixtures.make_valid_nt36532_fw(seed=20))
        mp_fw[-16:-14] = b"\x91\x5f"
        csot_fw = bytearray(fixtures.make_valid_nt36532_fw(seed=30))
        csot_fw[-16:-14] = b"\x91\x5f"
        other_pid_fw = fixtures.make_valid_nt36532_fw(seed=40)
        cands = []
        for rel_p, raw_b in (
            ("/odm/firmware/tp/23926/FW_NT36532_HUAXING.img", bytes(prod_fw)),
            ("/odm/firmware/tp/23926/FW_NT36532_HUAXING_MP.img", bytes(mp_fw)),
            ("/odm/firmware/tp/23926/FW_NT36532_HUAXING_NEW.img", bytes(mp_fw)),
            ("/odm/firmware/tp/23926/FW_NT36532_CSOT.img", bytes(csot_fw)),
            ("/odm/firmware/tp/23926/FW_NT36532_BOE.img", other_pid_fw),
            ("/odm/firmware/tp/23926/FW_NT36532_HUAXING.img.bak", other_pid_fw),
        ):
            item = device_firmware.build_nt36532_candidate(rel_p, raw_b, "23927", project_explicit=True, source_rank=0)
            if item is not None:
                cands.append(item)
        chosen_score, chosen_payload, chosen_path = device_firmware.choose_touch_firmware(cands)
        self.assertEqual(chosen_path, "/odm/firmware/tp/23926/FW_NT36532_HUAXING.img")
        self.assertEqual(chosen_payload, bytes(prod_fw))
        for version in (dict(android_api=34), dict(os_version="14"), dict(android_api=35, os_version="16")):
            with self.assertRaises(ValueError):
                baseline.check_android_version(version)
        zap = fixtures.make_valid_zap_fw()
        for nodes in ([], fixtures.zap_nodes(enabled=False), fixtures.zap_nodes(no_map=False),
                      fixtures.zap_nodes(size=4096)):
            with self.assertRaises(ValueError):
                device_firmware.verify_live_fdt_zap_compatibility(_make_fdt(nodes), zap)
        device_firmware.verify_live_fdt_zap_compatibility(_make_fdt(fixtures.zap_nodes()), zap)

    def test_local_unlock_disk_verifies_optional_board2_in_firmware_and_wifi_digests(self):
        from tests.test_touch_keyboard_and_live_update import _make_blob, _make_fake_board2

        class FakeLocalDisk(tablet_setup.LocalDisk):
            def __init__(self, mem):
                self._mem = mem
                self.gpt_progress = None
                self.step_progress = None

            def read_gpt(self):
                return self._mem.read_gpt()

            def partition_size(self, name):
                if name == "metadata":
                    return 64 * tablet_setup.MIB
                return self._mem.partition_size(name)

            def node(self, name):
                return Path("/dev/mock-" + name)

            def dump(self, name, path):
                return self._mem.dump(name, path)

            def read_partition(self, name):
                return self._mem.read_partition(name)

            def digest(self, name, size=None):
                return self._mem.digest(name, size)

            def require_recovery(self, **_kwargs):
                return None

            def preflight_boot_slot(self, _slot):
                return None

        blobs = {
            "opd2404-nt36532-fw": fixtures.make_valid_nt36532_fw(seed=51),
            "opd2404-a750-gmu-fw": fixtures.make_valid_gmu_fw(),
            "opd2404-a750-sqe-fw": fixtures.make_valid_sqe_fw(),
            "opd2404-a750-zap-fw": fixtures.make_valid_zap_fw(),
        }
        amss = _make_blob(b"guardrail-amss")
        m3 = _make_blob(b"guardrail-m3")
        bdf = _make_blob(b"guardrail-bdf")
        regdb = _make_blob(b"guardrail-regdb")
        board2 = _make_fake_board2(bdf, regdb)
        board2_other = _make_fake_board2(_make_blob(b"guardrail-bdf-2"), regdb)
        vpu = _make_blob(b"guardrail-vpu")

        wifi_with_board2 = {
            "amss.bin": amss,
            "m3.bin": m3,
            "board.bin": bdf,
            "regdb.bin": regdb,
            "board-2.bin": board2,
        }
        wifi_without_board2 = {k: v for k, v in wifi_with_board2.items() if k != "board-2.bin"}

        def run_unlock(staged_wifi, expected_wifi):
            with tempfile.TemporaryDirectory() as tmp:
                run_dir = Path(tmp) / "run"
                run_dir.mkdir()
                mem = MemoryDevice()
                mem.info["wifi_sha256"] = device_firmware.wifi_digest(expected_wifi)
                mem.info["firmware_sha256"] = device_firmware.firmware_digest(blobs, expected_wifi, vpu)
                runtime = tablet_setup.TabletRuntime()
                runtime.disk = FakeLocalDisk(mem)
                runtime.info = lambda **_kwargs: dict(mem.info)

                def fake_verify_required(*, slot, labels_dir, linux_fw_dir):
                    ath_dir = Path(linux_fw_dir) / "ath12k/WCN7850/hw2.0"
                    ath_dir.mkdir(parents=True, exist_ok=True)
                    for name, data in staged_wifi.items():
                        (ath_dir / name).write_bytes(data)
                    (Path(linux_fw_dir) / device_firmware.VPU_FILE).parent.mkdir(parents=True, exist_ok=True)
                    (Path(linux_fw_dir) / device_firmware.VPU_FILE).write_bytes(vpu)
                    return dict(blobs)

                real_read_bytes = Path.read_bytes

                def fake_read_bytes(path_obj):
                    if path_obj == Path("/sys/firmware/fdt"):
                        return _make_fdt(fixtures.zap_nodes())
                    return real_read_bytes(path_obj)

                try:
                    with (patch.object(tablet_setup, "RUN", run_dir),
                          patch.object(tablet_setup, "LABELS", Path(tmp) / "labels"),
                          patch.object(tablet_setup, "_run", return_value="1"),
                          patch.object(device_firmware, "verify_required_firmware", side_effect=fake_verify_required),
                          patch.object(Path, "read_bytes", autospec=True, side_effect=fake_read_bytes)):
                        runtime.execute(
                            "unlock-disk",
                            dict(action="install", confirmed=True, erase_userdata=True,
                                 serial=mem.info["serial"], version="0.6.70", android_gib=64),
                        )
                finally:
                    runtime.close()

        # 含可选 board-2.bin 时，平板侧校验摘要必须与主机在线检查一致
        run_unlock(wifi_with_board2, wifi_with_board2)
        # 不含 board-2.bin 时继续向后兼容
        run_unlock(wifi_without_board2, wifi_without_board2)
        # board-2.bin 内容与在线检查不一致时必须拒绝
        with self.assertRaisesRegex(ValueError, "固件与在线检查记录不一致"):
            run_unlock(wifi_with_board2 | {"board-2.bin": board2_other}, wifi_with_board2)
