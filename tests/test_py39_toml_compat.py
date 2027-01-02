# SPDX-License-Identifier: BSD-2-Clause-Patent
"""验证自包含升级器可在没有 tomllib 的系统 Python 下运行。"""

from __future__ import annotations

import ast
import hashlib
import io
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from installer import _toml, state
from scripts import build_pad_companion
from tests.synthetic_fixtures import BOOT_TOML
from tools import build_installer_img

try:
    import tomllib
except ModuleNotFoundError:
    tomllib = None

ROOT = Path(__file__).resolve().parents[1]
SAMPLE = r'''
# 跨行转义与注释
bare-key_1 = "a\\b\t\u4e2d\U0001F600" # 行末注释
path = 'C:\tmp\#test'
text = """
first\
  second"""
multiline = ''' + "'''\nA\n#B'''" + r'''
[section]
a.b = [1_024, -3, 0xFF_FF, # 行内注释
       3.25e-3, true, false, { k = "v", 'x.y' = [1, 2] },]
[a.b]
d = 2026-12-29T12:34:56Z
["a"."c"]
"q.u" = "hello"
[[entry]]
id = "first"
[entry.child]
ok = true
[[entry]]
id = "next"
'''


class PythonCompatibilityTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with patch.dict(sys.modules, {"tomllib": None}):
            cls.fallback = runpy.run_path(str(ROOT / "installer/_toml.py"))

    @unittest.skipUnless(tomllib, "逐键比对需要标准库 tomllib")
    def test_parse_published_inputs(self):
        self.assertIs(_toml.loads, tomllib.loads)
        self.assertIs(_toml.load, tomllib.load)
        for name, data in [
            ("board.toml", (ROOT / "board.toml").read_bytes()),
            ("pins/upstream-sources.lock.toml", (ROOT / "pins/upstream-sources.lock.toml").read_bytes()),
            ("unixnu.toml", BOOT_TOML), ("sample", SAMPLE.encode()),
        ]:
            with self.subTest(name=name):
                expected = tomllib.load(io.BytesIO(data))
                self.assertEqual(self.fallback["load"](io.BytesIO(data)), expected)
                self.assertEqual(self.fallback["loads"](data.decode()), expected)

    def test_invalid_input(self):
        error = self.fallback["TOMLDecodeError"]
        self.assertTrue(issubclass(error, ValueError))
        for invalid in ("x=1\nx=2", "x.y=1\n[x]", "[x]\n[x]", "x={a=1,a=2}",
                        "x={a=1}\nx.b=2", "x=[1,,2]", "x=01", "x=0x_FF", "x=1e",
                        'x="\\q"', "x='a\nb'", "[[x]", "x=TRUE", "x=1 garbage"):
            with self.subTest(invalid=invalid), self.assertRaises(error):
                self.fallback["loads"](invalid)

    def test_stream_digest(self):
        data = b"abc" * 500000
        self.assertEqual(state.stream_sha256(io.BytesIO(data)).digest(), hashlib.sha256(data).digest())

    def test_bundled_syntax_and_entry_point(self):
        self.assertIn("_toml", build_installer_img.RUNTIME["installer"])
        self.assertIn("_zstd", build_installer_img.RUNTIME["installer"])
        self.assertIn("macho_signature", build_installer_img.RUNTIME["toolchain"])
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "pad-update"
            build_pad_companion.build_self_contained_pad_update(binary)
            with zipfile.ZipFile(binary) as archive:
                self.assertIn("installer/_toml.py", archive.namelist())
                self.assertIn("toolchain/__init__.py", archive.namelist())
                self.assertIn("toolchain/macho_signature.py", archive.namelist())
                self.assertEqual(archive.read("installer/_zstd.py"),
                                 (ROOT / "installer/_zstd.py").read_bytes().replace(b"\r\n", b"\n"))
                for name in archive.namelist():
                    if name.endswith(".py") and archive.read(name).strip():
                        code = archive.read(name).decode()
                        ast.parse(code, filename=name, feature_version=(3, 9))
                        self.assertIn("from __future__ import annotations", code, name)
                        self.assertNotIn("hashlib.file_digest", code, name)
            command = [sys.executable, "-I", "-S", "-B", "-u", "-c",
                       "import runpy,sys; sys.modules['tomllib']=None; sys.argv.pop(0); "
                       "runpy.run_path(sys.argv[0], run_name='__main__')", str(binary)]
            result = subprocess.run(command + ["--help"], cwd=tmp, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("--release-dir", result.stdout)
            result = subprocess.run(command + ["--dry-run", "--no-proxy", "--cache-dir", tmp,
                                               "--release-dir", tmp], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("PROGRESS_DETAIL phase=release", result.stdout)
            self.assertIn("PROGRESS_DETAIL phase=failed", result.stdout)
            self.assertNotIn("Traceback", result.stderr)

            # Verify zipapp imports Mach-O signing dependents cleanly under both current Python
            # and macOS system /usr/bin/python3 (Python 3.9 zipimport requires toolchain/__init__.py).
            zip_import_check = (
                "import sys; sys.path.insert(0, sys.argv[1]); "
                "import scripts.build_pad_boot_switch, scripts.build_pad_baa_compat; "
                "assert hasattr(scripts.build_pad_boot_switch, 'resign_macho_adhoc')"
            )
            dir_import_check = (
                "import sys; sys.path.insert(0, sys.argv[1]); "
                "import scripts.build_pad_boot_switch, scripts.build_pad_baa_compat, scripts.stage_pad_dualmode; "
                "assert hasattr(scripts.build_pad_boot_switch, 'resign_macho_adhoc')"
            )
            extracted_zip = Path(tmp) / "pad_update_extracted"
            with zipfile.ZipFile(binary) as archive:
                archive.extractall(extracted_zip)
            interpreters = [sys.executable]
            if Path("/usr/bin/python3").is_file() and Path("/usr/bin/python3").resolve() != Path(sys.executable).resolve():
                interpreters.append("/usr/bin/python3")
            for interp in interpreters:
                res = subprocess.run(
                    [interp, "-I", "-B", "-c", zip_import_check, str(binary)],
                    cwd=tmp, capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, f"{interp} zipapp import failed: {res.stderr}")
                res = subprocess.run(
                    [interp, "-I", "-B", "-c", dir_import_check, str(extracted_zip)],
                    cwd=tmp, capture_output=True, text=True,
                )
                self.assertEqual(res.returncode, 0, f"{interp} extracted zipapp import failed: {res.stderr}")

            # Verify an isolated installer.img RUNTIME tree imports all boot/signing runtime modules.
            runtime_root = Path(tmp) / "opt_caihong"
            for extra in ("VERSION", "board.toml", "pins/upstream-sources.lock.toml"):
                dest = runtime_root / extra
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes((ROOT / extra).read_bytes())
            for folder, modules in build_installer_img.RUNTIME.items():
                for mod in modules:
                    rel = Path(folder) / f"{mod}.py"
                    dest = runtime_root / rel
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    dest.write_bytes((ROOT / rel).read_bytes())
            res = subprocess.run(
                [sys.executable, "-I", "-B", "-c",
                 dir_import_check + "; import installer.tablet_setup", str(runtime_root)],
                cwd=tmp, capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, f"isolated RUNTIME import failed: {res.stderr}")
