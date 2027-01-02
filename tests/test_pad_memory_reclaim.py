# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2404 低址内存回收：C 求解器对抗测试 + ADT 13 条硬保护表 + 发布参数禁令审计。"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from installer import assemble, prebuilt
from scripts import build_pad_release, pad_adt_identity
from tests.synthetic_fixtures import BOOT_TOML, make_root_policy, make_valid_adt_template


ROOT = Path(__file__).resolve().parent.parent


class PadMemoryReclaimTests(unittest.TestCase):
    def test_c_solver_locked_and_unlocked_adversarial_suite(self):
        src = ROOT / "tests/pad_memory_reclaim.c"
        with tempfile.TemporaryDirectory() as tmp:
            for extra_flags, tag in (
                ([], "s2=1 s3=1 ext=1"),
                (
                    [
                        "-DPAD_ENABLE_STAGE2_MPSS_RECLAIM=0",
                        "-DPAD_ENABLE_STAGE3_KERNEL_HEAD_RECLAIM=0",
                        "-DPAD_ENABLE_EXTENDED_RECLAIM_MASK=0",
                    ],
                    "s2=0 s3=0 ext=0",
                ),
            ):
                exe = Path(tmp) / ("test_reclaim_" + ("locked" if extra_flags else "default"))
                subprocess.run(
                    ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *extra_flags, str(src), "-o", str(exe)],
                    check=True,
                )
                out = subprocess.check_output([str(exe)], text=True)
                self.assertIn(f"PAD_MEMORY_RECLAIM_C_TESTS_OK ({tag})", out)

    def test_board_toml_kept_matches_c_header_and_is_disjoint_from_live_outside(self):
        ranges = pad_adt_identity.load_board_outside_kept_ranges()
        toml_blob = pad_adt_identity.pack_board_outside_kept()
        self.assertEqual(len(ranges), 13)
        self.assertEqual(len(toml_blob), 13 * 16)

        # 直接编译 C 头文件导出 kPadFixedKeepouts 小端字节串，与 board.toml 及生成 ADT 逐字节 + SHA-256 核对
        c_dumper = (
            '#include <stdint.h>\n'
            '#include <stdio.h>\n'
            '#include "package/PadMemoryReclaim.h"\n'
            'static int put_le64(uint64_t v) {\n'
            '    uint8_t b[8];\n'
            '    for (int i = 0; i < 8; i++) b[i] = (uint8_t)((v >> (i * 8)) & 0xFFU);\n'
            '    return fwrite(b, 1, 8, stdout) == 8 ? 0 : 1;\n'
            '}\n'
            'int main(void) {\n'
            '    for (size_t i = 0; i < PAD_FIXED_KEEPOUT_COUNT; i++) {\n'
            '        if (put_le64(kPadFixedKeepouts[i].base) != 0) return 1;\n'
            '        if (put_le64(kPadFixedKeepouts[i].size) != 0) return 1;\n'
            '    }\n'
            '    return 0;\n'
            '}\n'
        )
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "dump_keepouts.c"
            exe = Path(tmp) / "dump_keepouts"
            src.write_text(c_dumper, encoding="utf-8")
            subprocess.run(
                ["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{ROOT}", str(src), "-o", str(exe)],
                check=True,
            )
            c_blob = subprocess.check_output([str(exe)])

        adt_data, _slots = make_valid_adt_template()
        adt_ranges = pad_adt_identity.read_board_outside_kept(adt_data)
        adt_blob = pad_adt_identity.pack_board_outside_kept(adt_ranges)

        self.assertEqual(c_blob, toml_blob, "C kPadFixedKeepouts bytes diverge from board.toml")
        self.assertEqual(adt_blob, toml_blob, "Generated ADT outside-kept bytes diverge from board.toml")
        c_sha = hashlib.sha256(c_blob).hexdigest()
        toml_sha = hashlib.sha256(toml_blob).hexdigest()
        adt_sha = hashlib.sha256(adt_blob).hexdigest()
        self.assertEqual(c_sha, toml_sha)
        self.assertEqual(adt_sha, toml_sha)
        self.assertEqual(c_ranges := tuple(struct.iter_unpack("<QQ", c_blob)), ranges)
        self.assertEqual(adt_ranges, ranges)

        # 核对与 live 19 段现存 outside 区间零重叠（按 PadRam00..08 合并包络）
        live_outside = (
            (0x81CF8000, 0x8000), (0x81F20000, 0x580000), (0x84A00000, 0x2100000),
            (0xA3180000, 0x1D80000), (0xA4F08000, 0x011F8000), (0xB8000000, 0x1CE20000),
            (0xD7C00000, 0x400000), (0xFC800000, 0x3000000), (0xFFE00000, 0x200000),
        )
        for kb, ks in c_ranges:
            self.assertEqual(kb & 0x3FFF, 0)
            self.assertEqual(ks & 0x3FFF, 0)
            for ob, osz in live_outside:
                self.assertFalse(kb < ob + osz and ob < kb + ks, f"{kb:#x}+{ks:#x} overlaps {ob:#x}+{osz:#x}")

    def test_release_boot_args_forbid_unsafe_pa_and_validate_reclaim_args(self):
        for bad in (
            "-v audio-pa=0xb7000000",
            "-v opd2404-blackbox-pa=0xac000000",
            "-v opd2404-reclaim-kernel=3",
            "-v opd2404-reclaim-kernel=",
            "-v opd2404-reclaim-kernel",
            "-v opd2404-reclaim-mpss=2",
            "-v opd2404-reclaim-mask=0x100",
            "-v opd2404-reclaim-mask=-1",
            "-v opd2404-reclaim-mask=xyz",
            "-v opd2404-reclaim-mask=",
            "-v opd2404-reclaim-mask",
            "-v opd2404-reclaim-rw=2",
            {"audio-pa": "0xb7000000"},
            {"opd2404-blackbox-pa": "0xac000000"},
            {"opd2404-reclaim-kernel": "3"},
            {"opd2404-reclaim-mpss": 2},
            {"opd2404-reclaim-mask": "0x100"},
            {"opd2404-reclaim-mask": 256},
            {"opd2404-reclaim-mask": True},
            {"opd2404-reclaim-rw": 2},
        ):
            with self.subTest(bad=bad), self.assertRaises(prebuilt.ComplianceError):
                prebuilt.audit_kernel_args(bad)
        # 默认省略（开箱默认开启 8 路）、显式 0（一键关闭）及合法排障掩码均允许通过
        for good in (
            "-v serial=3",
            "-v opd2404-reclaim-mask=0",
            "-v opd2404-reclaim-mask=0x00 opd2404-reclaim-rw=0",
            "-v opd2404-reclaim-mask=0xff opd2404-reclaim-rw=1",
            "-v opd2404-reclaim-mask=0x01 opd2404-reclaim-rw=0",
            "-v opd2404-reclaim-kernel=0 opd2404-reclaim-mpss=0",
            "-v opd2404-reclaim-kernel=1 opd2404-reclaim-mpss=1",
            {"opd2404-reclaim-mask": 0},
            {"opd2404-reclaim-mask": "0xff", "opd2404-reclaim-rw": 1},
            {"opd2404-reclaim-kernel": 2, "opd2404-reclaim-mpss": 1},
        ):
            with self.subTest(good=good):
                prebuilt.audit_kernel_args(good)

    def test_adt_outside_kept_upsert_audit_and_legacy_stage_boot_migration(self):
        data, _slots = make_valid_adt_template()
        buf = bytearray(data)
        # 已含完整 13 条时幂等返回 False
        self.assertFalse(pad_adt_identity.add_board_outside_kept(buf))
        self.assertEqual(len(pad_adt_identity.read_board_outside_kept(buf)), 13)

        # 删除某条必选保护区（如 SMEM 0x81D00000）必须被 audit_adt_runtime 拒绝
        trimmed = [r for r in pad_adt_identity.load_board_outside_kept_ranges() if r[0] != 0x81D00000]
        self.assertTrue(pad_adt_identity.add_board_outside_kept(buf, ranges=trimmed))
        with self.assertRaisesRegex(prebuilt.ComplianceError, "未完整覆盖"):
            prebuilt.audit_adt_runtime(buf)

        # 模拟旧版模板（完全不含 darwinboot-memory-outside-kept），经 _stage_boot 自动补齐并重算身份偏移
        legacy_buf = bytearray(data)
        nodes = {}
        pad_adt_identity._walk_adt_all(legacy_buf, 0, (), nodes)
        c_start, c_count, _c_end, c_props = nodes[("chosen",)]
        _off, _len, p_start, p_span = c_props["darwinboot-memory-outside-kept"]
        struct.pack_into("<I", legacy_buf, c_start, c_count - 1)
        del legacy_buf[p_start:p_start + p_span]
        legacy_offsets = pad_adt_identity.recompute_identity_offsets(legacy_buf)
        with self.assertRaisesRegex(prebuilt.ComplianceError, "缺少"):
            prebuilt.audit_adt_template(bytes(legacy_buf), legacy_offsets)

        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            for name, payload in (
                ("stage0.bin", b"s0"),
                ("uefi.bin", b"uefi"),
                ("kernel.macho.adt", bytes(legacy_buf)),
                ("identity-offsets.json", json.dumps(legacy_offsets).encode()),
                ("unixnu.toml", BOOT_TOML),
                ("root-policies.bin", make_root_policy()),
            ):
                (t / name).write_bytes(payload)
            boot = t / "out_boot"
            build_pad_release._stage_boot(
                boot, t / "stage0.bin", t / "uefi.bin", t / "kernel.macho.adt",
                t / "identity-offsets.json", t / "unixnu.toml", t / "root-policies.bin",
                version="0.6.89",
            )
            final_adt = (boot / "kernel.macho.adt").read_bytes()
            final_offsets = json.loads((boot / "identity-offsets.json").read_text(encoding="utf-8"))
            prebuilt.audit_adt_template(final_adt, final_offsets)
            self.assertEqual(len(pad_adt_identity.read_board_outside_kept(final_adt)), 13)

    def test_xnu_reclaim_patch_format_and_registration(self):
        patch_path = ROOT / "patches/xnu/opd2404-memory-reclaim.patch"
        raw = patch_path.read_bytes()
        self.assertNotIn(b"\r", raw, "opd2404-memory-reclaim.patch must use LF line endings")
        text = raw.decode("utf-8")
        self.assertIn("opd2404_reclaim_collect_ranges", text)
        self.assertIn("pmap_adopt_outside_page", text)
        self.assertIn("vm_page_create_canonical", text)
        series = (ROOT / "patches/xnu/edge-series").read_text(encoding="utf-8").splitlines()
        self.assertIn("opd2404-memory-reclaim.patch", series)


if __name__ == "__main__":
    unittest.main()
