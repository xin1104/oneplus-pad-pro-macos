# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline macOS OTA tests. All ESPs, releases, keys and kernel inputs are synthetic."""

import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import io
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
import urllib.error
import zipfile

from installer import assemble, device_firmware, macos_online_update as ota, prebuilt
from scripts import build_pad_companion
from tests.synthetic_fixtures import (
    BOOT_TOML, make_board_userland, make_policy_anchor, make_root_policy,
    make_valid_adt_template, wifi_kernel,
)


class DiskutilTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.mount = Path(tmp.name) / "Volumes/OPD2404 Boot"
        self.current = self.mount / "EFI/UniXNU"
        self.current.mkdir(parents=True)
        system = patch.object(sys, "platform", "darwin")
        system.start()
        self.addCleanup(system.stop)

    def diskutil(self, entries, infos=()):
        replies = iter(infos)
        calls = []

        def run(command, **kwargs):
            self.assertEqual(command[0], "/usr/sbin/diskutil")
            calls.append(command[1:])
            if command[1] == "list":
                value = {"AllDisksAndPartitions": entries}
            elif command[1] == "info":
                value = next(replies)
            else:
                value = None
            raw = plistlib.dumps(value) if value is not None else b""
            return subprocess.CompletedProcess(command, 0, raw, b"")

        mocked = patch.object(ota.subprocess, "run", side_effect=run)
        mocked.start()
        self.addCleanup(mocked.stop)
        return calls

    def test_whole_disk_automount_precedes_other_efi(self):
        (self.current / "kernel.macho.adt").touch()
        calls = self.diskutil([
            {"DeviceIdentifier": "disk0", "Partitions": [{"DeviceIdentifier": "disk0s1", "Content": "EFI"}]},
            {"DeviceIdentifier": "disk4", "VolumeName": "UNIXNUPAD", "Size": 1 << 30,
             "Content": "DOS_FAT_32", "MountPoint": str(self.mount)},
        ])
        self.assertEqual(ota.locate_macos_esp_mount(), (self.mount, "disk4", False))
        self.assertEqual(calls, [["list", "-plist"]])

    def test_whole_disk_mount_and_unmount_on_validation_failure(self):
        (self.current / "Payloads").mkdir()
        (self.current / "Payloads/kernel.macho.adt").touch()
        calls = self.diskutil([{"DeviceIdentifier": "disk2", "MediaName": "OPD2404 Boot"}],
                              [{"MountPoint": ""}, {"MountPoint": str(self.mount)}])
        with self.assertRaisesRegex(ValueError, "gpuaddon"):
            ota.perform_online_update(version="v0.6.61", cache_dir=self.mount.parent / "cache", dry_run=True)
        self.assertEqual(calls, [["list", "-plist"], ["info", "-plist", "disk2"], ["mount", "disk2"],
                                 ["info", "-plist", "disk2"], ["unmount", "disk2"]])

    def test_whole_disk_mount_success(self):
        (self.current / "Payloads").mkdir()
        (self.current / "Payloads/kernel.macho.adt").touch()
        calls = self.diskutil([{"DeviceIdentifier": "disk7", "VolumeName": "UNIXNUPAD", "Size": 1 << 30}],
                              [{"VolumeName": "UNIXNUPAD"}, {"MountPoint": str(self.mount)}])
        self.assertEqual(ota.locate_macos_esp_mount(), (self.mount, "disk7", True))
        self.assertEqual(calls.count(["mount", "disk7"]), 1)
        self.assertNotIn(["unmount", "disk7"], calls)

    def test_info_only_name_and_no_duplicate_mount(self):
        (self.current / "kernel.macho.adt").touch()
        calls = self.diskutil([{"DeviceIdentifier": "disk8", "Size": 1 << 30}],
                              [{"MediaName": "OPD2404 Boot", "MountPoint": str(self.mount)}])
        self.assertEqual(ota.locate_macos_esp_mount(), (self.mount, "disk8", False))
        self.assertEqual(len(calls), 2)

    def test_failed_mount_readback_then_nested_volume(self):
        (self.current / "kernel.macho.adt").touch()
        calls = self.diskutil([
            {"DeviceIdentifier": "disk2", "VolumeName": "UNIXNUPAD"},
            {"DeviceIdentifier": "disk1", "Partitions": [{"DeviceIdentifier": "disk1s3", "VolumeName": "unixnu-boot"}]},
        ], [{"VolumeName": "UNIXNUPAD"}, None, {"MountPoint": str(self.mount)}])
        self.assertEqual(ota.locate_macos_esp_mount(), (self.mount, "disk1s3", False))
        self.assertIn(["unmount", "disk2"], calls)
        self.assertNotIn(["unmount", "disk1s3"], calls)

    def test_incomplete_layouts_are_not_combined(self):
        (self.current / "Payloads").mkdir()
        for i, name in enumerate(ota._OLD_PAYLOADS):
            (self.current / ("Payloads" if i else "") / name).touch()
        self.assertIsNone(ota._payload_dir(self.current))


class _WebReply(io.BytesIO):
    """带 status 与最终 URL 的响应替身，覆盖 resolve 使用的 opener.open 返回对象接口。"""

    def __init__(self, body: bytes = b"", url: str = ""):
        super().__init__(body)
        self.status = 200
        self.url = url

    def geturl(self):
        return self.url


class ReleaseTests(unittest.TestCase):
    REPO = "xin1104/oneplus-pad-pro-macos"
    WEB_LATEST = "https://github.com/xin1104/oneplus-pad-pro-macos/releases/latest"
    WEB_ATOM = "https://github.com/xin1104/oneplus-pad-pro-macos/releases.atom"
    TAG_BASE = "https://github.com/xin1104/oneplus-pad-pro-macos/releases/tag/"
    API_BASE = "https://api.github.com/repos/xin1104/oneplus-pad-pro-macos/releases"

    @staticmethod
    def reply(value):
        return _WebReply(json.dumps(value).encode())

    def redirect_reply(self, tag):
        return _WebReply(b"", self.TAG_BASE + tag)

    def atom_reply(self, tags):
        entries = "".join(
            f'<entry><link rel="alternate" type="text/html" href="{self.TAG_BASE}{tag}"/>'
            f'<title>{tag}</title></entry>'
            for tag in tags
        )
        body = ('<?xml version="1.0" encoding="UTF-8"?><feed xmlns="http://www.w3.org/2005/Atom">'
                f'<title>Release notes from {self.REPO}</title>{entries}</feed>')
        return _WebReply(body.encode("utf-8"))

    @staticmethod
    def urls(opener):
        return [c.args[0].full_url for c in opener.open.call_args_list]

    @patch.object(ota.apple_inputs, "build_url_opener")
    def test_web_latest_redirect_resolves_without_api(self, build):
        opener = build.return_value
        opener.open.return_value = self.redirect_reply("v0.6.88")
        self.assertEqual(ota.resolve_latest_release_version(proxy="http://localhost:7890"), "0.6.88")
        build.assert_called_once_with("http://localhost:7890")
        self.assertEqual(self.urls(opener), [self.WEB_LATEST])

    @patch.object(ota.apple_inputs, "build_url_opener")
    def test_web_latest_prerelease_tag_falls_back_to_api(self, build):
        opener = build.return_value
        opener.open.side_effect = [
            self.redirect_reply("v0.6.88-beta.1"),   # /releases/latest 若指向预发布则不予采用
            self.reply({"tag_name": "v0.6.87"}),
        ]
        self.assertEqual(ota.resolve_latest_release_version(), "0.6.87")
        self.assertEqual(self.urls(opener), [self.WEB_LATEST, self.API_BASE + "/latest"])

    @patch.object(ota.apple_inputs, "build_url_opener")
    def test_web_failure_falls_back_to_api_latest_404_list(self, build):
        opener = build.return_value
        opener.open.side_effect = [
            urllib.error.URLError("web blocked"),
            urllib.error.HTTPError("latest", 404, "missing", {}, None),
            self.reply([{"draft": True, "tag_name": "v9.9.9"},
                        {"draft": False, "prerelease": True, "tag_name": "v0.6.62"},
                        {"draft": False, "prerelease": False, "tag_name": "v0.6.61-rc.10+arm64"},
                        {"draft": False, "prerelease": False, "tag_name": "v0.6.61-beta.1"},
                        {"draft": False, "prerelease": False, "tag_name": "0.6.60"}]),
        ]
        self.assertEqual(ota.resolve_latest_release_version(proxy="http://localhost:7890"), "0.6.60")
        build.assert_called_with("http://localhost:7890")
        self.assertEqual(self.urls(opener),
                         [self.WEB_LATEST, self.API_BASE + "/latest", self.API_BASE + "?per_page=10"])
        opener.open.reset_mock()
        opener.open.side_effect = [urllib.error.URLError("web blocked"),
                                   urllib.error.HTTPError("latest", 403, "rate limit", {}, None)]
        with self.assertRaises(urllib.error.HTTPError):
            ota.resolve_latest_release_version()
        # 403 属不可重试：只尝试一次 API，不触发列表回退
        self.assertEqual(self.urls(opener), [self.WEB_LATEST, self.API_BASE + "/latest"])

    def test_latest_valid_and_invalid_tags_fall_back_to_api(self):
        for tag in ("v0.6.60", "0.6.61", "v1.2.3-rc.1+build.01", "v1.2.3-beta.1", "0.6", "v1.2.03",
                    "1.2.3-01", "1.0.0-rc..1", "v1.2.3\n", "1.2.3+bad/path", None):
            with self.subTest(tag=tag), patch.object(ota.apple_inputs, "build_url_opener") as build:
                opener = build.return_value
                opener.open.side_effect = [urllib.error.URLError("web unavailable"),
                                           self.reply({"tag_name": tag})]
                if tag in ("v0.6.60", "0.6.61"):
                    self.assertEqual(ota.resolve_latest_release_version(), tag.removeprefix("v"))
                else:
                    with self.assertRaises(ValueError):
                        ota.resolve_latest_release_version()
                self.assertEqual(self.urls(opener), [self.WEB_LATEST, self.API_BASE + "/latest"])

    @patch.object(ota.apple_inputs, "build_url_opener")
    def test_prerelease_channel_prefers_highest_semver_and_promotes_stable(self, build):
        opener = build.return_value
        # 网页 atom 通道：取最高 SemVer，且不访问 API
        opener.open.return_value = self.atom_reply(["v0.6.63-beta.2", "v0.6.63-beta.10", "v0.6.60"])
        self.assertEqual(ota.resolve_latest_release_version(allow_prerelease=True), "0.6.63-beta.10")
        self.assertEqual(self.urls(opener), [self.WEB_ATOM])
        # 正式版加入后按其 SemVer 优先
        opener.open.reset_mock()
        opener.open.return_value = self.atom_reply(["v0.6.63-beta.10", "v0.6.63"])
        self.assertEqual(ota.resolve_latest_release_version(allow_prerelease=True), "0.6.63")
        self.assertEqual(self.urls(opener), [self.WEB_ATOM])
        # 网页 atom 失败时回退 API，行为与旧版一致
        opener.open.reset_mock()
        opener.open.side_effect = [
            urllib.error.URLError("web unavailable"),
            self.reply([
                {"draft": True, "prerelease": True, "tag_name": "v9.9.9-beta.1"},
                {"draft": False, "prerelease": True, "tag_name": "v0.6.63-beta.2"},
                {"draft": False, "prerelease": True, "tag_name": "v0.6.63-beta.10"},
                {"draft": False, "prerelease": False, "tag_name": "v0.6.60"},
            ]),
        ]
        self.assertEqual(ota.resolve_latest_release_version(allow_prerelease=True), "0.6.63-beta.10")
        self.assertEqual(self.urls(opener), [self.WEB_ATOM, self.API_BASE + "?per_page=20"])

    def test_cli_prerelease_flag_forwarded(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(ota, "perform_online_update") as mocked:
            rc = ota.main(["--prerelease", "--dry-run", "--cache-dir", tmp])
        self.assertEqual(rc, 0)
        self.assertTrue(mocked.call_args.kwargs["allow_prerelease"])


class OnlineUpdateTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)
        self.esp = self.base / "ESP"
        self.current = self.esp / "EFI/UniXNU"
        self.previous = self.esp / "EFI/PREV/UniXNU"
        self.current.mkdir(parents=True)
        self.previous.mkdir(parents=True)
        (self.previous / "retired").write_bytes(b"v0.6.59")
        (self.previous.parent / "keep").write_bytes(b"preserved")

    def test_rename_failure_restores_both_trees(self):
        candidate = self.esp / "candidate"
        candidate.mkdir()
        (self.current / "old").touch()
        orig = Path.replace

        def replace(src, dst):
            if src == candidate and dst == self.current:
                raise OSError("injected rename failure")
            return orig(src, dst)

        with patch.object(Path, "replace", replace), patch.object(ota, "_swap_dirs", return_value=False):
            with self.assertRaisesRegex(OSError, "injected"):
                ota._publish_boot(candidate, self.current)
        self.assertTrue((self.current / "old").is_file())
        self.assertTrue((self.previous / "retired").is_file())
        self.assertEqual(sorted(p.name for p in self.previous.parent.iterdir()), ["UniXNU", "keep"])

    def test_exchange_error_preserves_current_previous_and_candidate(self):
        (self.current / "old").touch()
        candidate = self.esp / "candidate"
        candidate.mkdir()
        (candidate / "new").touch()
        with (patch.object(sys, "platform", "darwin"),
              patch.object(ota, "_swap_dirs", side_effect=OSError("I/O error")),
              self.assertRaises(OSError)):
            ota._publish_boot(candidate, self.current)
        self.assertTrue((self.current / "old").is_file())
        self.assertTrue((self.previous / "retired").is_file())
        self.assertTrue((candidate / "new").is_file())

    def test_flat_release_config_and_failed_verification(self):
        stage = self.base / "stage"
        stage.mkdir()
        for name in ("kernel.macho", "board.adt", "addon.bin", "trustcache", "root.vroot"):
            (stage / name).write_bytes(name.encode())
        config = BOOT_TOML.decode() + 'path = "kernel.macho"\n'
        with patch.object(ota, "file_sha256", side_effect=["bad", "expected"]), self.assertRaises(ValueError):
            ota._stage_boot(self.esp, stage, config, lambda *args: None)
        self.assertTrue((self.previous / "retired").is_file())
        self.assertFalse(list(self.current.parent.glob(".ota-*")))
        ota._stage_boot(self.esp, stage, config, lambda *args: None)
        self.assertEqual((self.current / "kernel.macho").read_bytes(), b"kernel.macho")
        self.assertEqual(ota._payload_dir(self.current), self.current)

    def test_darwin_directory_exchange(self):
        (self.current / "old").touch()
        candidate = self.esp / "candidate"
        candidate.mkdir()
        (candidate / "new").touch()

        def exchange(a, b):
            self.assertEqual((a, b), (self.previous, self.current))
            tmp = self.esp / "swap"
            a.replace(tmp)
            b.replace(a)
            tmp.replace(b)
            return True

        with (
            patch.object(sys, "platform", "darwin"),
            patch.object(os, "sync", create=True),
            patch.object(ota, "_swap_dirs", side_effect=exchange),
        ):
            ota._publish_boot(candidate, self.current)
        self.assertTrue((self.current / "new").is_file())
        self.assertTrue((self.previous / "old").is_file())

    @unittest.skipUnless(Path("/usr/bin/openssl").is_file(), "需要 /usr/bin/openssl")
    def test_no_python_crypto_still_rejects_invalid_policy(self):
        kernel, policy = self.base / "kernel", self.base / "policy"
        kernel.write_bytes(wifi_kernel() + make_policy_anchor())
        data = bytearray(make_root_policy())
        policy.write_bytes(data)
        with patch.dict(sys.modules, {"cryptography.exceptions": None}):
            ota._verify_root_policy(policy, kernel)
            data[-50] ^= 1  # 第三个签名，保留策略头与表校验值
            policy.write_bytes(data)
            with self.assertRaisesRegex(ValueError, "签名"):
                ota._verify_root_policy(policy, kernel)
            kernel.write_bytes(wifi_kernel())
            with self.assertRaisesRegex(ValueError, "公钥"):
                ota._verify_root_policy(policy, kernel)

    def _release_and_zipapp(self, *, wrong_offset=False, with_extras=False):
        boot, kernel, userland = [self.base / name for name in ("boot", "kernel", "userland")]
        boot.mkdir()
        template, offsets = make_valid_adt_template()
        if wrong_offset:
            offsets["unique_chip_id"][0] += 1
        (boot / "kernel.macho.adt").write_bytes(template)
        (boot / "identity-offsets.json").write_text(json.dumps(offsets))
        (boot / "unixnu.toml").write_bytes(BOOT_TOML + b'path = "Payloads/kernel.macho"\n')
        make_board_userland(userland)
        # Exercise the production wrapper, including the pinned kit, ABI flags
        # and page size, using only a synthetic prelinker and kernel.
        kit = kernel / "prelink/kits/XnuPrelink"
        scripts = {
            "fileset_segmented.py": b'"""\n        # corecrypto authenticates the relocated __text bytes in a fileset.\n'
                                    b'        if native is None:\n            native = self.pairs.get(target)\n"""\n',
            "emit_prelink.py": b"import sys, pathlib\n"
                               b"def arg(name): return sys.argv[sys.argv.index(name)+1]\n"
                               b"assert arg('--page-size') == '16384'\n"
                               b"assert pathlib.Path(arg('--prelinked')).read_bytes() == b'fixture-kc'\n"
                               b"pathlib.Path(arg('--output')).write_bytes(pathlib.Path(arg('--kernel')).read_bytes())\n",
        }
        digest = hashlib.sha256()
        for rel in sorted(assemble.PRELINK_FILES):
            source = scripts.get(rel, b"")
            (kit / rel).parent.mkdir(parents=True, exist_ok=True)
            (kit / rel).write_bytes(source)
            digest.update(rel.encode() + b"\0" + hashlib.sha256(source).digest())
        profile = kernel / prebuilt.PRELINK_PROFILE
        profile.parent.mkdir(parents=True)
        profile.write_bytes(b'[kernel.prelink]\nroots=["fixture"]\n')
        (kernel / "mach.test").write_bytes(wifi_kernel() + make_policy_anchor())
        (kernel / "startup.o.json").write_text(json.dumps({"arguments": [
            "-mkernel", "-fptrauth-function-pointer-type-discrimination", "-fptrauth-block-descriptor-pointers",
            "-DXNU_BOARD_OPD2404=1", "--target=arm64e-apple-macos27.0",
        ]}))
        release = self.base / "release"
        stages = {"boot": boot, "kernel": kernel, "userland": userland}
        image = None
        if with_extras:
            image = self.base / "installer.img"
            image.write_bytes(b"unused installer")
            host = stages["host_tools"] = self.base / "host-tools"
            host.mkdir()
            (host / "tool").write_bytes(b"unused host tool")
        prebuilt.pack_release(stages, release, version="0.6.61", installer_img=image)
        binary = self.base / "pad-update"
        bundle = build_pad_companion.build_self_contained_pad_update(binary)
        # Adjust pins only in the temporary test app, never in the repository.
        spec = assemble.BOARD["kernel"]["prelink"]
        with zipfile.ZipFile(io.BytesIO(bundle)) as source, zipfile.ZipFile(binary, "w") as target:
            for item in source.infolist():
                raw = source.read(item)
                if item.filename == "board.toml":
                    raw = raw.replace(spec["kit_sha256"].encode(), digest.hexdigest().encode())
                    raw = raw.replace(spec["kernelcache_sha256"].encode(), hashlib.sha256(b"fixture-kc").hexdigest().encode())
                target.writestr(item, raw)
        cache = self.base / "cache"
        cache.mkdir()
        (cache / "kernelcache.decompressed").write_bytes(b"fixture-kc")
        py_flags = ["-B", "-u"] if (os.name == "nt" and not Path("/usr/bin/openssl").is_file()) else ["-I", "-S", "-B", "-u"]
        return [sys.executable, *py_flags, str(binary), "--yes", "--esp-dir", str(self.esp),
                "--release-dir", str(release), "--cache-dir", str(cache)]

    def _old_payloads(self, directory):
        directory.mkdir(exist_ok=True)
        (directory / "kernel.macho").write_bytes(b"v0.6.60")
        adt = bytearray(make_valid_adt_template(chip_id_bytes=b"OPD2404!")[0])
        assemble._set_adt_property(adt, ("chosen",), "opd2404-a750-gmu-fw", b"fixture-firmware")
        (directory / "kernel.macho.adt").write_bytes(adt)
        (directory / "kernel.macho.vroot").write_bytes(make_root_policy())
        (self.current / "Resources").mkdir()
        (self.current / "Resources/icon").write_bytes(b"local-icon")
        stage = self.base / "old-addon"
        radio = stage / "vendor/addon" / device_firmware.RADIO_DIR
        radio.mkdir(parents=True)
        for i, name in enumerate(device_firmware.WIFI_FIRMWARE):
            (radio / name).write_bytes(bytes(range(i, i + 128)))
        (stage / "userland").mkdir()
        (stage / "userland/cdhashes.json").write_text(json.dumps(["ab" * 20]))
        modules = {key: struct.pack("<I16sI", 2, bytes([i]) * 16, 1) + bytes([i]) * 20 + b"\x02\0\0\0"
                   for i, key in enumerate(assemble.TRUST, 1)}
        assemble._compose_components(modules, stage, install_id="-")
        shutil.copyfile(stage / "addon.bin", directory / "kernel.macho.gpuaddon")
        shutil.copyfile(stage / "trustcache", directory / "kernel.macho.trustcache")

    def _upgrade(self, layout, *, download=False):
        command = self._release_and_zipapp(with_extras=True)
        self._old_payloads(self.current / layout)
        old = {f.relative_to(self.current): f.read_bytes() for f in self.current.rglob("*") if f.is_file()}
        requests = []
        if download:
            release = self.base / "release"

            class Endpoint(BaseHTTPRequestHandler):
                def do_GET(self):
                    requests.append(self.path)
                    path = release / self.path.rsplit("/", 1)[-1]
                    if not self.path.startswith("/v0.6.61/") or not path.is_file():
                        self.send_error(404)
                        return
                    self.send_response(200)
                    self.send_header("Content-Length", str(path.stat().st_size))
                    self.end_headers()
                    self.wfile.write(path.read_bytes())

                def log_message(self, *args):
                    pass

            server = self.enterContext(HTTPServer(("127.0.0.1", 0), Endpoint))
            worker = threading.Thread(target=server.serve_forever, daemon=True)
            worker.start()
            self.addCleanup(worker.join)
            self.addCleanup(server.shutdown)
            pos = command.index("--release-dir")
            command[pos:pos + 2] = ["--release-base", f"http://127.0.0.1:{server.server_port}", "--version", "v0.6.61"]
        else:
            # Stock macOS: only the three consumed archives, no native zstd.
            (self.base / "release" / prebuilt.INSTALLER_NAME).unlink()
            (self.base / "release" / prebuilt.ARCHIVE_NAMES["host_tools"]).unlink()
            pos = command.index(str(self.base / "pad-update"))
            command[pos:pos] = [
                "-c", "import runpy, shutil, sys; which = shutil.which; "
                "shutil.which = lambda name, *a, **kw: None if name == 'zstd' else which(name, *a, **kw); "
                "sys.modules.update({'compression': None, 'compression.zstd': None, 'zstandard': None}); "
                "sys.argv.pop(0); runpy.run_path(sys.argv[0], run_name='__main__')",
            ]
        result = subprocess.run(command, cwd=self.base, capture_output=True, text=True,
                                encoding="utf-8", errors="replace", timeout=45,
                                env={**os.environ, "no_proxy": "127.0.0.1", "PYTHONIOENCODING": "utf-8"})
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        events = [line.split() for line in result.stdout.splitlines() if line.startswith("PROGRESS ")]
        numbers = [int(p) for _, p, _ in events]
        self.assertEqual(numbers, sorted(set(numbers)))
        self.assertEqual(events[-1], ["PROGRESS", "100", "complete"])
        self.assertEqual([s for _, _, s in events[-5:]], ["inherit", "compose", "backup", "switch", "complete"])
        if download:
            assets = [prebuilt.SUMS_NAME, prebuilt.MANIFEST_NAME,
                      *(prebuilt.ARCHIVE_NAMES[k] for k in ("boot", "kernel", "userland"))]
            self.assertEqual(requests, ["/v0.6.61/" + name for name in assets])
            self.assertEqual([int(p) for _, p, s in events if s == "download"], [4, 14, 24, 34])
        for rel, data in old.items():
            self.assertEqual((self.previous / rel).read_bytes(), data)
        self.assertEqual((self.previous / "Payloads/kernel.macho").read_bytes(), b"v0.6.60")
        self.assertFalse((self.previous / "retired").exists())
        self.assertTrue((self.previous.parent / "keep").is_file())
        self.assertEqual((self.current / "Resources/icon").read_bytes(), b"local-icon")
        self.assertEqual(sorted(p.name for p in self.esp.joinpath("EFI").iterdir()), ["PREV", "UniXNU"])
        new = self.current / "Payloads"
        self.assertEqual((new / "kernel.macho").read_bytes(), wifi_kernel() + make_policy_anchor())
        adt = (new / "kernel.macho.adt").read_bytes()
        self.assertIn(b"OPD2404!", adt)
        self.assertIn(b"fixture-firmware", adt)
        self.assertEqual((new / "kernel.macho.vroot").read_bytes(), (self.previous / layout / "kernel.macho.vroot").read_bytes())
        addon = ota.parse_ngpuadd2_entries(new / "kernel.macho.gpuaddon")
        self.assertEqual(addon[device_firmware.RADIO_DIR + "/amss.bin"][1], bytes(range(128)))
        self.assertIn("bin/boot-switch", addon)
        self.assertEqual(ota.extract_base_trustcache_modules(new / "kernel.macho.trustcache"),
                         ota.extract_base_trustcache_modules(self.previous / layout / "kernel.macho.trustcache"))

    def test_zipapp_upgrade_payloads(self):
        self._upgrade("Payloads")

    def test_zipapp_upgrade_flat(self):
        self._upgrade("", download=True)

    def test_local_update_checks_every_present_file_and_all_required_archives(self):
        self._release_and_zipapp(with_extras=True)
        release = self.base / "release"
        for name in ("kernel.macho", *ota._OLD_PAYLOADS):
            (self.current / name).write_bytes(b"ok")

        def check():
            return ota.perform_online_update(release_dir=release, dry_run=True, esp_dir=self.esp,
                                             cache_dir=self.base / "cache")

        self.assertEqual(check()["version"], "0.6.61")
        for path in release.iterdir():
            original = path.read_bytes()
            path.write_bytes(bytes([original[0] ^ 1]) + original[1:])
            with self.subTest(corrupt=path.name), self.assertRaises(ValueError):
                check()
            path.write_bytes(original)
        (release / prebuilt.INSTALLER_NAME).unlink()
        self.assertTrue(check()["ok"])
        with self.assertRaises(ValueError):
            prebuilt.verify_release_dir(release, audit=False)
        (release / prebuilt.ARCHIVE_NAMES["host_tools"]).unlink()
        self.assertTrue(check()["ok"])
        for kind in ("boot", "kernel", "userland"):
            path = release / prebuilt.ARCHIVE_NAMES[kind]
            saved = path.rename(self.base / path.name)
            with self.subTest(missing=kind), self.assertRaises(ValueError):
                check()
            saved.rename(path)
        for name in ("unlisted.tar.zst", "unlisted.py", ".hidden"):
            extra = release / name
            extra.touch()
            with self.subTest(extra=name), self.assertRaises(ValueError):
                check()
            extra.unlink()

    @unittest.skipIf(os.name == "nt", "符号链接需要 Windows 开发人员模式")
    def test_local_update_rejects_links_even_for_optional_files(self):
        self._release_and_zipapp(with_extras=True)
        release = self.base / "release"
        for name in (prebuilt.INSTALLER_NAME, prebuilt.SUMS_NAME, prebuilt.MANIFEST_NAME,
                     prebuilt.ARCHIVE_NAMES["host_tools"]):
            path = release / name
            saved = path.rename(self.base / ("saved-" + name))
            path.symlink_to(saved)
            with self.subTest(link=name), self.assertRaises(ValueError):
                prebuilt.verify_update_dir(release)
            path.unlink()
            path.symlink_to(self.base / "missing")
            with self.subTest(dangling=name), self.assertRaises(ValueError):
                prebuilt.verify_update_dir(release)
            path.unlink()
            saved.rename(path)

    def test_wrong_adt_offset_rejected_before_prelink(self):
        command = self._release_and_zipapp(wrong_offset=True)
        self._old_payloads(self.current / "Payloads")
        result = subprocess.run(
            command, cwd=self.base, capture_output=True, text=True,
            encoding="utf-8", errors="replace", timeout=30,
            env={**os.environ, "PYTHONIOENCODING": "utf-8"},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("ADT", result.stderr)
        self.assertNotIn("PROGRESS 68 prelink", result.stdout)
        self.assertEqual((self.current / "Payloads/kernel.macho").read_bytes(), b"v0.6.60")

    def test_inherited_adt_rechecked_after_identity(self):
        template, _ = make_valid_adt_template()
        old, _ = make_valid_adt_template(chip_id_bytes=b"OPD2404!")
        apply = assemble.apply_board_identity
        for path, key, value in ((("defaults",), "aks-sls", bytes(4)),
                                 (("chosen",), "text-fixups", b"unexpected\0")):
            def corrupt(tree):
                apply(tree)
                assemble._set_adt_property(tree, path, key, value)

            with self.subTest(key=key), patch.object(assemble, "apply_board_identity", corrupt):
                with self.assertRaises(prebuilt.ComplianceError):
                    ota.inherit_adt_from_previous(template, old)

    def test_tampered_archive_never_commits(self):
        command = self._release_and_zipapp()
        (self.base / "release" / prebuilt.ARCHIVE_NAMES["boot"]).write_bytes(b"corrupt")
        result = subprocess.run(command, cwd=self.base, capture_output=True, text=True,
                                encoding="utf-8", errors="replace", timeout=30,
                                env={**os.environ, "PYTHONIOENCODING": "utf-8"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SHA-256", result.stderr)
        self.assertNotIn("PROGRESS 100", result.stdout)
        self.assertTrue((self.previous / "retired").is_file())
