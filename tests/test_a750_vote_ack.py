# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the real board HFI exchange against the pinned AArch64 firmware queue."""
import ast
import os
from pathlib import Path
import platform
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
KIT = Path(os.environ.get('UNIXNU_ADRENO_FIRMWARE', ROOT / 'sources/UniXNU/kits/AdrenoFirmware'))


@unittest.skipUnless(platform.machine() in ('arm64', 'aarch64') and (KIT / 'AdrenoHfi.c').is_file(),
                     'requires AArch64 and the pinned UniXNU kits/AdrenoFirmware')
class VoteAck(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        tmp = Path(cls.tmp.name)
        cls.exe = tmp / 'test'
        tree = ast.parse((ROOT / 'scripts/build_pad_a750_dma.py').read_text())
        call, = [n.value for n in ast.walk(tree) if isinstance(n, ast.Assign)
                 and any(isinstance(t, ast.Name) and t.id == 'board_hfi' for t in n.targets)]
        code = (KIT / 'AdrenoHfi.c').read_text()
        for before, after in ast.literal_eval(call.args[1]).items():
            if code.count(before) != 1:
                raise ValueError('HFI input differs from board pin')
            code = code.replace(before, after)
        (tmp / 'hfi.c').write_text(ast.literal_eval(call.args[2]) + code)
        inc = (ROOT / 'package/PadA750HfiStartup.inc').read_text()
        exchange = inc[inc.index('static AdrenoHfiStatus padA750HfiExchange('):inc.index('struct PadA750GxObservation')]
        harness = (ROOT / 'tests/a750_vote_ack.inc').read_text().replace('@EXCHANGE@', exchange)
        dcvs = (ROOT / 'package/PadA750Dcvs.inc').read_text()
        harness = harness.replace('@VOTE@', dcvs[dcvs.index('static bool padGpuVote('):
                                                dcvs.index('static void padGovernA750()')])
        flags = ['-I', KIT, '-I', ROOT / 'package', '-Wall', '-Wextra', '-Werror']
        subprocess.run(['cc', '-std=c11', *flags, '-c', tmp / 'hfi.c', '-o', tmp / 'hfi.o'], check=True)
        subprocess.run(['c++', '-std=c++17', *flags, tmp / 'hfi.o', '-x', 'c++', '-', '-o', cls.exe],
                       input=harness, text=True, check=True)

    def test_vote_ack_paths(self):
        for case in ('irq', 'lost', 'early', 'absent', 'unrelated', 'corrupt', 'firmware', 'unhealthy', 'other', 'startup', 'runtime', 'timeout'):
            with self.subTest(case=case):
                run = subprocess.run([self.exe, case], text=True, capture_output=True, timeout=5)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
