# SPDX-License-Identifier: BSD-2-Clause-Patent
"""在临时 Git 检出和真实签名的合成插件上检查上游锁与双向发布校验。"""

import hashlib
import io
import json
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from installer import prebuilt
from scripts import build_pad_boot_switch as switch, build_pad_companion as companion
from scripts import build_pad_native_metal_r3 as r3, build_pad_release as release
from scripts import build_pad_storage_kernel as kernel
from scripts import build_pad_upstream_gpu_sync as sync, stage_pad_dualmode as stage, upstream_pins as pins
from tests import test_release_and_rootfs_builder as release_fixtures
from tests.synthetic_fixtures import make_board_userland, make_gpu_bundle
from tools import build_installer_img as image


class TempCase(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)


class LockTests(TempCase):
    def test_schema(self):
        lock = self.root / "lock.toml"
        original = pins.DEFAULT_LOCKFILE.read_text(encoding="utf-8")
        nm = pins.load_upstream_lock()["nativemetal"]
        for key, value in (
            ("schema_version", "true"), ("schema_version", "2"), ("repository", '"NativeMetal"'),
            ("url", '"http://example.org"'), ("commit", '"ed1ac63"'),
            ("commit", json.dumps(nm["commit"].upper())), ("tree", '"' + "a" * 39 + '"'),
            ("tree", '"' + "A" * 40 + '"'), ("require_clean", "1"), ("cargo_locked", '"yes"'),
            *(("default_path", json.dumps(v)) for v in ("", " ", "/tmp", "\\root", "C:dir", "C:\\dir")),
        ):
            with self.subTest(key=key, value=value):
                old = next(line for line in original.splitlines() if line.startswith(key + " ="))
                lock.write_text(original.replace(old, f"{key} = {value}", 1), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, key):
                    pins.load_upstream_lock(lock)

    def test_offline_consistency(self):
        with patch("subprocess.run", side_effect=AssertionError("离线对账不应执行外部命令")):
            sources = pins.check_lock_consistency()
        self.assertEqual(len(sources), 12)
        for rel, names in (
            ("feeds.toml", ("sm8550_common", "sheng_ufs")),
            ("scripts/prepare_pad_firmware.py", ("uefi_caihong",)),
            ("scripts/prepare_pad_touch_inputs.py", ("sheng_novatek_touch", "sheng_hid_input")),
            ("toolchain/build.py", ("llvm_pad",)),
        ):
            target = self.root / rel
            target.parent.mkdir(exist_ok=True)
            raw = (pins.ROOT / rel).read_text(encoding="utf-8")
            if "sheng_hid_input" in names:
                raw += '\nHID_COMMIT = "' + sources["sheng_hid_input"]["commit"] + '"\n'
            for name in names:
                with self.subTest(name=name):
                    target.write_text(raw.replace(sources[name]["commit"], "f" * 40), encoding="utf-8")
                    with self.assertRaisesRegex(ValueError, name):
                        pins.check_lock_consistency(repo_root=self.root)
                    target.write_text(raw, encoding="utf-8")
                    pins.check_lock_consistency(repo_root=self.root)


class CheckoutTests(TempCase):
    def setUp(self):
        super().setUp()
        self.repo = self.root / "NativeMetal"
        self.repo.mkdir()
        self.lock = self.root / "board/pins/upstream-sources.lock.toml"
        self.lock.parent.mkdir(parents=True)
        shutil.copyfile(pins.DEFAULT_LOCKFILE, self.lock)
        self.git("init", "-q")
        self.source = self.repo / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
        self.source.parent.mkdir(parents=True)
        self.source.write_bytes(b"// fixture\n")
        self.git("add", ".")
        self.git("commit", "-q", "-m", "合成源码")
        self.head = self.git("rev-parse", "HEAD")

    def git(self, *args):
        return subprocess.check_output(
            ["git", "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
             "-c", "commit.gpgSign=false", "-c", "core.autocrlf=false", "-C", self.repo, *args],
            text=True).strip()

    def test_checkout_and_atomic_update(self):
        with self.assertRaisesRegex(ValueError, r"\.git"):
            pins.inspect_git_checkout(self.source.parent)
        with self.assertRaisesRegex(ValueError, "commit"):
            pins.verify_locked_checkout("nativemetal", lock_path=self.lock)
        before = self.lock.read_bytes()
        with self.assertRaisesRegex(ValueError, "commit"):
            pins.update_lock_entry("nativemetal", self.repo, commit="f" * 40, lock_path=self.lock)
        with patch.object(Path, "replace", side_effect=OSError("中断")), self.assertRaises(OSError):
            pins.update_lock_entry("nativemetal", self.repo, lock_path=self.lock)
        self.assertEqual(self.lock.read_bytes(), before)
        args = ["update", "nativemetal", "--lockfile", str(self.lock),
                "--checkout", str(self.repo), "--commit", self.head]
        with patch("sys.stdout", new_callable=io.StringIO) as out:
            pins.main(args)
        self.assertEqual(json.loads(out.getvalue())["tree"], self.git("rev-parse", "HEAD^{tree}"))
        actual = pins.verify_locked_checkout("nativemetal", lock_path=self.lock)
        self.assertTrue(actual["pinned"] and actual["cargo_locked"])
        self.assertEqual(actual["commit"], self.head)
        updated = pins.update_lock_entry("mesa", self.repo, lock_path=self.lock)
        self.assertEqual(updated["tree"], actual["tree"])
        self.assertNotIn(b"\r", self.lock.read_bytes())
        with patch("sys.stdout", new_callable=io.StringIO) as out:
            pins.main(["--lockfile", str(self.lock), "verify", "--only", "nativemetal,mesa",
                       "--checkout", f"mesa={self.repo}"])
        self.assertEqual(set(json.loads(out.getvalue())), {"nativemetal", "mesa"})
        before = self.lock.read_bytes()
        (self.repo / "untracked").write_bytes(b"dirty")
        with self.assertRaisesRegex(ValueError, "dirty"):
            pins.verify_locked_checkout("nativemetal", lock_path=self.lock)
        self.assertTrue(pins.verify_locked_checkout("mesa", self.repo, lock_path=self.lock)["dirty"])
        with self.assertRaisesRegex(ValueError, "dirty"):
            sync.git_rev(self.repo)
        with self.assertRaises(SystemExit), patch("sys.stderr", new_callable=io.StringIO):
            pins.main(args)
        self.assertEqual(self.lock.read_bytes(), before)
        (self.repo / "untracked").unlink()
        self.lock.write_bytes(before.replace(actual["tree"].encode(), b"0" * 40, 1))
        with self.assertRaisesRegex(ValueError, "tree"):
            pins.verify_locked_checkout("nativemetal", lock_path=self.lock)

    def test_build_rejects_wrong_commit_dirty_and_non_git_mesa(self):
        mesa = self.root / "mesa"
        mesa.mkdir()
        with (patch.object(r3, "DRV", self.repo), patch.object(r3, "MESA_SRC", mesa),
              patch.object(r3, "tool_environment") as compile_env):
            args = ["--lockfile", str(self.lock)]
            with self.assertRaisesRegex(ValueError, "commit"):
                r3.main(args)
            pins.update_lock_entry("nativemetal", self.repo, lock_path=self.lock)
            self.source.write_bytes(b"modified")
            with self.assertRaisesRegex(ValueError, "dirty"):
                r3.main(args)
            record = pins.verify_locked_checkout("nativemetal", self.repo, lock_path=self.lock,
                                                 allow_unpinned=True)
            self.assertFalse(record["pinned"])
            self.assertTrue(record["dirty"])
            self.source.write_bytes(b"// fixture\n")
            with self.assertRaisesRegex(ValueError, r"\.git"):
                r3.main(args)
            compile_env.assert_not_called()


class MetalBuildTests(TempCase):
    def test_kernel_preflight_precedes_loading_upstream_code(self):
        source = self.root / "adreno740"
        argv = ["build", "--direct-ufs", "--a750-graphics", "--a750-upstream", str(source)]
        with (patch("sys.argv", argv), patch.dict("os.environ"), patch.object(kernel, "ROOT", self.root),
              patch.object(kernel, "verify_locked_checkout", side_effect=[{}, ValueError("拒绝 GPU")]) as check,
              self.assertRaisesRegex(ValueError, "拒绝 GPU")):
            kernel.main()
        self.assertEqual([call.args for call in check.call_args_list],
                         [("unixnu", self.root / "sources/UniXNU"), ("adreno740", source)])
        self.assertFalse(check.call_args.kwargs["allow_unpinned"])

    def test_cargo_lock_is_required_and_passed_to_cargo(self):
        env = {"PAD_METAL_LLVM": "llvm", "PAD_METAL_SDK": "sdk", "PATH": ""}
        with (patch.object(r3, "DRV", self.root), patch.object(r3, "STAGE", self.root / "stage"),
              patch.object(r3, "subprocess") as commands, patch("builtins.print")):
            with self.assertRaisesRegex(ValueError, "Cargo.lock"):
                r3.build_rust_authenticated(env)
            commands.run.assert_not_called()
            lock = self.root / "Cargo.lock"
            lock.write_bytes(b"version = 4\n")
            archive = r3.STAGE / "rust-target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
            (archive.parent / "deps").mkdir(parents=True)
            archive.write_bytes(b"raw archive")
            (archive.parent / "deps/module.bc").write_bytes(b"IR")

            def output(cmd, **kwargs):
                if cmd[1] == "t":
                    return "module.o\n"
                Path(cmd[2]).write_bytes(b"signed IR")
                return "Signed function addresses 1, authenticated indirect calls 1\n"

            def run(cmd, **kwargs):
                if cmd[1] == "rcsD":
                    Path(cmd[2]).write_bytes(b"authenticated archive")

            commands.check_output.side_effect = output
            commands.run.side_effect = run
            with patch.object(r3, "ensure_pac_tool", return_value=archive):
                _, record = r3.build_rust_authenticated(env)
            self.assertEqual(record["cargo_lock_sha256"], hashlib.sha256(lock.read_bytes()).hexdigest())
            cmd = commands.run.call_args_list[0].args[0]
            self.assertLess(cmd.index("rustc"), cmd.index("--locked"))
            self.assertLess(cmd.index("--locked"), cmd.index("--"))

    def test_link_report_and_signed_metadata(self):
        """模拟交叉编译工具的输出，执行真实的资源清单生成、签名和报告校验。"""
        sources = pins.load_upstream_lock()
        nm = dict(sources["nativemetal"], dirty=False, pinned=True)
        out = self.root / "driver"
        make_gpu_bundle(self.root)
        raw = self.root / prebuilt.METAL_BUNDLE / prebuilt.METAL_BINARY
        shutil.copyfile(raw, self.root / "NativeAdrenoMetal.raw")
        (self.root / "NativeAdrenoMetal.map").write_bytes(b"")
        seed = self.root / "seed"
        seed.mkdir()
        (seed / "seed.bin").write_bytes(b"cache")
        cargo_hash = hashlib.sha256(b"cargo").hexdigest()

        def run(cmd, **kwargs):
            if "-S" in cmd:
                binary = Path(cmd[-1])
                contents = binary.parents[1]
                slots = {1: (contents / "Info.plist").read_bytes(),
                         3: (contents / "_CodeSignature/CodeResources").read_bytes()}
                switch.resign_macho_adhoc(binary, prebuilt.METAL_IDENT, special_slots=slots, main_binary=False)

        with (patch.multiple(r3, STAGE=self.root, OUT=out, MESA_COMPILER_LIBS=[]),
              patch.object(r3, "subprocess") as commands, patch("builtins.print"),
              patch.object(r3, "resign_macho_adhoc", create=True, wraps=switch.resign_macho_adhoc) as resign,
              patch.object(r3, "machine_authentication", return_value={"blraaz": 1, "retab": 1})):
            commands.run.side_effect = run
            commands.check_output.side_effect = ["", "UUID: 12345678-1234-1234-1234-123456789012"]
            env = {"PAD_METAL_BIN": "bin", "PAD_METAL_LLVM": "llvm", "PAD_METAL_SDK": "sdk"}
            r3.link_and_audit(env, raw, raw, raw, {"cargo_lock_sha256": cargo_hash},
                              nm_pin=nm, mesa_revision=sources["mesa"]["commit"], seed_cache=seed)
        resign.assert_called_once()
        self.assertFalse(resign.call_args.kwargs["main_binary"])
        self.assertEqual(set(resign.call_args.kwargs["special_slots"]), {1, 3})
        bundle = out / "staging/NativeAdrenoMetal.bundle"
        gpu = (bundle / "Contents/Resources/gpu-build.json").read_bytes()
        meta = json.loads(gpu)
        self.assertNotIn(b"ed1ac63", gpu)
        self.assertNotIn("native_metal_source", meta)
        self.assertNotIn("native_metal_upstream", meta)
        self.assertNotIn(str(r3.DRV), gpu.decode())
        self.assertEqual(meta["native_metal_commit"], nm["commit"])
        self.assertEqual(meta["native_metal_tree"], nm["tree"])
        self.assertEqual(meta["cargo_lock_sha256"], cargo_hash)
        self.assertEqual(meta["precompiled_seed_entries"], 1)
        self.assertIn(nm["commit"][:12], meta["cache_build"])
        self.assertIn(meta["binary_uuid"][:16], meta["cache_build"])
        report = json.loads((out / "plugin-build.json").read_bytes())
        component = prebuilt.verify_native_metal_bundle(bundle, plugin_report=report)
        self.assertEqual(component["gpu_build_sha256"], hashlib.sha256(gpu).hexdigest())
        for key in ("info_plist_sha256", "code_resources_sha256", "gpu_build_sha256"):
            self.assertEqual(report[key], component[key])
        files, hashes = {}, []
        self.assertEqual(stage.stage_native_metal_into_addon(files, hashes, out), component)
        self.assertEqual(stage.stage_native_metal_into_addon(files, hashes), component)
        self.assertEqual(hashes, [component["cdhash"]])
        with patch.object(prebuilt, "verify_native_metal_bundle", return_value=component):
            (bundle / "Contents/Resources/air-cache/seed.bin").write_bytes(b"changed")
            with self.assertRaisesRegex(prebuilt.ComplianceError, "暂存过程中"):
                stage.stage_native_metal_into_addon(files, hashes, out)
            (bundle / "Contents/Resources/air-cache/seed.bin").write_bytes(b"cache")
        self.assertEqual(stage.stage_native_metal_into_addon(files, hashes), component)
        for key in ("cdhash", "sha256"):
            bad = dict(report, plugin=dict(report["plugin"], **{key: "bad"}))
            with self.assertRaisesRegex(prebuilt.ComplianceError, "plugin-build"):
                prebuilt.verify_native_metal_bundle(bundle, plugin_report=bad)
        del report["files"]["Contents/Resources/air-cache/seed.bin"]
        with self.assertRaisesRegex(prebuilt.ComplianceError, "files"):
            prebuilt.verify_native_metal_bundle(bundle, plugin_report=report)
        files[prebuilt.METAL_MARKER] = (0o644, b"")
        with self.assertRaisesRegex(prebuilt.ComplianceError, "publish"):
            stage.stage_native_metal_into_addon(files, hashes)


class BundleTests(TempCase):
    def setUp(self):
        super().setUp()
        self.userland = self.root / "userland"
        self.addon = self.userland / "addon"
        make_board_userland(self.userland)
        self.bundle = self.addon / prebuilt.METAL_BUNDLE
        self.contents = self.bundle / "Contents"
        self.gpu = self.contents / "Resources/gpu-build.json"
        self.seal = self.contents / "_CodeSignature/CodeResources"
        self.binary = self.bundle / prebuilt.METAL_BINARY
        self.output = self.root / "release"
        self.measured = prebuilt.verify_native_metal_bundle(self.addon)
        self.components = {"native_metal": self.measured}

    def resign(self):
        """重签并同步信任清单，使反例只在被测的来源检查处失败。"""
        slots = {1: (self.contents / "Info.plist").read_bytes(), 3: self.seal.read_bytes()}
        raw = switch.resign_macho_adhoc(self.binary, prebuilt.METAL_IDENT, special_slots=slots, main_binary=False)
        signed = switch.verify_macho_cdhash(raw, prebuilt.METAL_IDENT, special_slots=slots, bundle=True)
        hashes = self.userland / "cdhashes.json"
        hashes.write_bytes(json.dumps(json.loads(hashes.read_bytes()) + [signed["cdhash"]]).encode())

    def pack(self):
        return prebuilt.pack_release({"userland": self.userland}, self.output, components=self.components)

    def test_resigned_invalid_metadata_rejected_in_both_audits(self):
        meta = json.loads(self.gpu.read_bytes())
        for change, message in (
            ({"native_metal_commit": "ed1ac63"}, "native_metal_commit"),
            ({"native_metal_commit": "f" * 40}, "native_metal_commit"),
            ({"mesa_revision": "e" * 40}, "mesa_revision"),
            ({"native_metal_upstream": "ed1ac63"}, "gpu-build"),
            ({"native_metal_source": "/host/NativeMetal"}, "gpu-build"),
            ({"native_metal_dirty": True}, "dirty"),
            ({"native_metal_pinned": False}, "pinned"),
        ):
            with self.subTest(change=change):
                self.gpu.write_bytes(json.dumps(meta | change).encode())
                switch.write_bundle_code_resources(self.contents)
                self.resign()
                self.pack()
                with self.assertRaisesRegex(prebuilt.ComplianceError, message):
                    prebuilt.verify_release_dir(self.output)
                with self.assertRaisesRegex(prebuilt.ComplianceError, message):
                    release._audit_userland_archive(self.output / prebuilt.ARCHIVE_NAMES["userland"])

    def test_unsigned_tampering_and_special_slots(self):
        for path, error in ((self.gpu, "CodeResources"), (self.binary, "代码页"),
                            (self.contents / "Info.plist", "特殊槽位 -1"), (self.seal, "特殊槽位 -3")):
            with self.subTest(name=path.name):
                before = path.read_bytes()
                modified = bytearray(before)
                if path == self.binary:
                    modified[8192] ^= 1
                else:
                    modified.extend(b" ")
                path.write_bytes(modified)
                self.pack()
                with self.assertRaisesRegex(prebuilt.ComplianceError, error):
                    prebuilt.verify_release_dir(self.output)
                path.write_bytes(before)

    def test_seal_and_resource_sets(self):
        extra = self.gpu.with_name("unsealed.data")
        extra.write_bytes(b"extra")
        with self.assertRaisesRegex(prebuilt.ComplianceError, "CodeResources"):
            prebuilt.verify_native_metal_bundle(self.bundle)
        extra.unlink()
        original = self.seal.read_bytes()
        for field in ("files", "files2", "hash", "hash2"):
            data = plistlib.loads(original)
            if field in ("files", "files2"):
                data[field]["Resources/ghost"] = data[field]["Resources/gpu-build.json"]
            else:
                data["files2"]["Resources/gpu-build.json"][field] = b"bad"
            self.seal.write_bytes(plistlib.dumps(data))
            self.resign()
            with self.subTest(field=field), self.assertRaisesRegex(prebuilt.ComplianceError, "CodeResources"):
                prebuilt.verify_native_metal_bundle(self.bundle)

    def test_missing_bundle_marker_and_trust_entry(self):
        hashes = self.userland / "cdhashes.json"
        before = json.loads(hashes.read_bytes())
        hashes.write_bytes(json.dumps([h for h in before if h != self.measured["cdhash"]]).encode())
        self.pack()
        with self.assertRaisesRegex(prebuilt.ComplianceError, "cdhashes.json"):
            prebuilt.verify_release_dir(self.output)
        hashes.write_bytes(json.dumps(before).encode())
        marker = self.addon / prebuilt.METAL_MARKER
        marker.write_bytes(b"")
        self.pack()
        with self.assertRaisesRegex(prebuilt.ComplianceError, "publish"):
            prebuilt.verify_release_dir(self.output)
        marker.unlink()
        shutil.rmtree(self.bundle)
        self.pack()
        with self.assertRaisesRegex(prebuilt.ComplianceError, "NativeAdrenoMetal"):
            prebuilt.verify_release_dir(self.output)

    def test_archive_checks_original_unix_mode(self):
        original = prebuilt._check_items

        def strip_exec(items, kind):
            rows = original(items, kind)
            for member, _ in rows:
                if member.name == "addon/" + prebuilt.METAL_BUNDLE + "/" + prebuilt.METAL_BINARY:
                    member.mode = 0o644
            return rows

        with patch.object(prebuilt, "_check_items", side_effect=strip_exec):
            self.pack()
        with self.assertRaisesRegex(prebuilt.ComplianceError, "权限"):
            prebuilt.verify_release_dir(self.output)

    def test_resource_link_is_not_a_regular_file(self):
        target = self.root / "outside.json"
        target.write_bytes(self.gpu.read_bytes())
        self.gpu.unlink()
        try:
            self.gpu.symlink_to(target)
        except OSError:
            self.skipTest("当前主机缺少创建符号链接的权限")
        with self.assertRaisesRegex(prebuilt.ComplianceError, "链接"):
            prebuilt.verify_native_metal_bundle(self.bundle)

    def test_components_schema_and_bundle_digest(self):
        self.pack()
        self.assertEqual(prebuilt.verify_release_dir(self.output)["components"], self.components)
        for key in self.measured:
            bad = self.measured.copy()
            del bad[key]
            with self.subTest(missing=key), self.assertRaises(prebuilt.ComplianceError):
                prebuilt.validate_components_manifest({"native_metal": bad})
        for invalid in ([], {"native_metal": None}, {"native_metal": dict(self.measured, dirty=0)},
                        {"native_metal": dict(self.measured, cdhash="F" * 40)},
                        {"native_metal": dict(self.measured, gpu_build_sha256="a" * 63)}):
            with self.subTest(invalid=invalid), self.assertRaises(prebuilt.ComplianceError):
                prebuilt.pack_release({"userland": self.userland}, self.output, components=invalid)
        (self.contents / "PkgInfo").write_bytes(b"BNDL????")
        self.pack()
        with self.assertRaisesRegex(prebuilt.ComplianceError, "native_metal"):
            prebuilt.verify_release_dir(self.output)

    def test_distributed_lock_and_git_free_verifier(self):
        lock_name = "pins/upstream-sources.lock.toml"
        expected = pins.DEFAULT_LOCKFILE.read_bytes()
        with patch("subprocess.Popen", side_effect=AssertionError("插件校验不能启动子进程")):
            self.assertEqual(prebuilt.verify_native_metal_bundle(
                self.addon, **prebuilt.native_metal_expectations()), self.measured)
            data = companion.build_self_contained_pad_update(self.root / "pad-update")
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                self.assertEqual(archive.read(lock_name), expected)
                self.assertNotIn("scripts/upstream_pins.py", archive.namelist())
            path = "opt/caihong/" + lock_name
            entries = dict(image._members(image.build_overlay(), extract={path}))
            self.assertEqual(entries[path][1], expected)


class ReleaseTests(unittest.TestCase):
    def test_explicit_bundle_full_release_and_manifest_tampering(self):
        """重算发布清单外层摘要，确认校验能发现组件声明自身的缺失或失配。"""
        fixture = release_fixtures.ReleaseTests("test_complete_release")
        self.addCleanup(fixture.doCleanups)
        fixture.setUp()
        # 独立构建的插件覆盖旧 addon 中的同名文件。
        addon = fixture.root / "replacement"
        make_gpu_bundle(addon)
        (fixture.root / "addon" / prebuilt.METAL_BUNDLE / "Contents/Resources/stale").write_bytes(b"stale")
        real_popen = subprocess.Popen

        def no_git(args, *rest, **kwargs):
            self.assertNotIn(Path(args[0]).name.lower(), {"git", "git.exe"})
            return real_popen(args, *rest, **kwargs)

        with patch("subprocess.Popen", side_effect=no_git):
            manifest = release.build_release(**fixture.args, gpu_bundle=addon / prebuilt.METAL_BUNDLE)
            self.assertEqual(release.verify_release(fixture.output), manifest)
            self.assertEqual(prebuilt.verify_release_dir(fixture.output), manifest)
        measured = prebuilt.verify_native_metal_bundle(addon)
        self.assertEqual(manifest["components"], {"native_metal": measured})
        path = fixture.output / prebuilt.MANIFEST_NAME
        sums = fixture.output / prebuilt.SUMS_NAME
        for components in ({}, {"native_metal": dict(measured, binary_sha256="f" * 64)},
                           {"native_metal": dict(measured, commit="short")}):
            with self.subTest(components=components):
                before = hashlib.sha256(path.read_bytes()).hexdigest()
                path.write_bytes(json.dumps(dict(manifest, components=components)).encode())
                after = hashlib.sha256(path.read_bytes()).hexdigest()
                sums.write_bytes(sums.read_bytes().replace(before.encode(), after.encode()))
                with self.assertRaisesRegex(prebuilt.ComplianceError, "native_metal"):
                    release.verify_release(fixture.output)
                if components:
                    with self.assertRaisesRegex(prebuilt.ComplianceError, "native_metal"):
                        prebuilt.verify_release_dir(fixture.output)


if __name__ == "__main__":
    unittest.main()
