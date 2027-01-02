# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise UFS policy and recovery. The threaded harness needs a generated RootCommands.h."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
CXX = os.environ.get("CXX", "c++")


def newest_driver():
    if "PAD_UFS_DRIVER" in os.environ:
        return Path(os.environ["PAD_UFS_DRIVER"]).resolve()
    found = [p for p in ROOT.glob("out/build/**/opd2404-direct-ufs/ShengUfs/RootCommands.h") if "padUfsRecover" in p.read_text(encoding="utf-8")]
    return max(found, key=lambda p: p.stat().st_mtime).parent if found else None


class UfsReset(unittest.TestCase):
    def build(self, directory, source, *flags):
        binary = Path(directory) / (source.stem + (".exe" if os.name == "nt" else ""))
        compiler = CXX
        extra = []
        if os.uname().sysname == "Darwin" if hasattr(os, "uname") else False:
            has_san = any(str(f).startswith("-fsanitize=") for f in flags)
            if has_san and "CXX" not in os.environ:
                san_cxx = os.environ.get("PAD_SIM_SANITIZE_CXX") or "/opt/homebrew/opt/llvm/bin/clang++"
                if Path(san_cxx).exists():
                    compiler = san_cxx
                    sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
                    extra = ["-isysroot", sdk]
        subprocess.run([compiler, "-std=c++17", "-g", "-O1", "-Wall", *extra,
                        "-I", str(directory), *flags, str(source), "-o", str(binary)], check=True)
        return binary

    @unittest.skipUnless(shutil.which(CXX), "C++ compiler required")
    def test_sequence(self):
        sanitizers = [] if os.name == "nt" else ["-fsanitize=address,undefined"]
        with tempfile.TemporaryDirectory() as directory:
            for name in ("pad_ufs_reset", "pad_ufs_retry", "pad_ufs_hibern8"):
                with self.subTest(name=name):
                    source = ROOT / "tests" / (name + ".cpp")
                    binary = self.build(directory, source, "-Wextra", *sanitizers, "-I", str(ROOT / "package"))
                    subprocess.run([binary], check=True, timeout=30)

    def test_partitions_share_recovery(self):
        data = (ROOT / "package/DirectUfsData.inc").read_text(encoding="utf-8")
        for method in ("dataIo", "bootIo"):
            start = data.index("IOReturn NativeUfsBlock::" + method + " (")
            body = data[start:data.index("\n}", start)]
            self.assertIn("padUfsWriteRefused (0x2aU)", body)
            self.assertIn("hostRetryable (st, scsi, attempt)", body)
        self.assertIn("opd2404_nvram_guard_io", data)

    @unittest.skipIf(os.name == "nt", "the POSIX threaded harness needs Linux and generated ShengUfs headers")
    @unittest.skipUnless(shutil.which(CXX), "C++ compiler required")
    def test_threads(self):
        driver = newest_driver()
        if not driver:
            self.skipTest("no build with the reset in out/build")
        text = (ROOT / "package/DirectUfsData.inc").read_text(encoding="utf-8")
        part = text[text.index("struct PadAsyncReq {"):text.index('extern "C" unsigned opd2404_ufs_report (')]
        with tempfile.TemporaryDirectory() as directory:
            # Copies in which the ARM barriers are those of this computer.
            files = {"AsyncPart.inc": part}
            for origin in (driver, ROOT / "package"):
                for name in ("*.h", "PadUfs*.inc"):
                    files |= {p.name: p.read_text(encoding="utf-8") for p in origin.glob(name)}
            for name, text in files.items():
                text = re.sub(r'__asm__ volatile \("(dsb|dmb|isb)[^;]*;', "__atomic_thread_fence (__ATOMIC_SEQ_CST);", text)
                (Path(directory) / name).write_text(text, encoding="utf-8", newline="\n")
            source = ROOT / "tests/pad_ufs_recover.cpp"
            seconds = os.environ.get("PAD_UFS_SECONDS", "20")
            binary = self.build(directory, source, "-fsanitize=address,undefined", "-pthread", "-Wno-unused", "-Wno-attributes")
            marker = subprocess.run([binary, "1", "1", "silent-marker"], stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, timeout=10)
            self.assertEqual(marker.returncode, 0, marker.stdout[-2000:])
            self.assertTrue(marker.stdout.endswith("ok\n"), marker.stdout[-2000:])
            runs = [subprocess.Popen([binary, seconds, seed], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) for seed in ("1", "2", "3")]
            runs += [subprocess.Popen([binary, "1", seed, how], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                     for seed in ("1", "2", "3") for how in ("chip", "link")]
            for run in runs:
                out = run.communicate(timeout=int(seconds) + 90)[0]
                self.assertEqual(run.returncode, 0, out[-4000:])
                self.assertTrue(out.endswith("ok\n"), out[-4000:])
                print("\n".join(line for line in out.splitlines() if line.startswith(("rounds", "stopped"))))


if __name__ == "__main__":
    unittest.main()
