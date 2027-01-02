# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fault injection for the board's real soft-reset completion routine."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class MarkerRead(unittest.TestCase):
    def test_unknown_marker_must_not_acknowledge_dirty_writes(self):
        root = Path(__file__).resolve().parents[1]
        src = (root / 'package/PadUfsRecover.inc').read_text()
        func = src[src.index('bool PadUfsResetPort::unitReady ()'):]
        func = func[:func.index('\n}')+2]
        code = r"""
#include <cassert>
#include <cstdint>
#include "PadUfsReset.h"
struct PadUfsResetPort { bool unitReady(); };
struct UfsSlot { unsigned index; };
UfsSlot ufsSlot(unsigned s) { return {s}; }
struct { bool lastPin; } gPadRecover{};
struct { uint32_t recorded,opcode,rsp0,rsp6,rsp7,senseFmt,senseKey,asc,ascq,unsavedBefore; } gPadCacheLossDiag{};
PadUfsReset::Unsaved gPadUnsaved{};
unsigned gSlotCount=32, gPadResetProbeSlot, opd2404_ufs_unit_attentions;
bool gPadResetSawAttention,gPadChipVolatileMarker,gPadWbRestore;
constexpr int kIOReturnSuccess=0;
namespace PadUfsRetry { bool attention(uint32_t) { return true; } }
void IOSleep(int) {}
int probe,reads,writes;
bool attention=true, readable=true;
uint8_t marker=1;
int hostScsiDir(UfsSlot slot,int,const uint8_t *,int,int,int,int,uint32_t *) {
    if (!probe++ && attention) {
        assert(slot.index==gPadResetProbeSlot);
        gPadResetSawAttention=true;
        return 1;
    }
    return 0;
}
bool padResetUpiu(int,int,int op,int id,int,uint8_t *value) {
    if (op==5) {
        assert(id==14 && value);
        ++reads;
        if (readable) *value=marker;
        return readable;
    }
    ++writes; return true;
}
""" + func + r"""
int main(int argc, char **argv) {
    assert(argc==2);
    const char mode=argv[1][0];
    gPadChipVolatileMarker=mode!='n';
    attention=mode!='a';
    readable=mode!='u' && mode!='c';
    if (mode=='z') marker=0;
    if (mode=='b') marker=2;
    if (mode!='c') gPadUnsaved.wrote();
    PadUfsResetPort port;
    bool ok=port.unitReady();
    assert(gPadResetProbeSlot==0xffffffffu);
    if (mode=='u' || mode=='b' || mode=='n') {
        assert(!writes);
        return gPadUnsaved.lost ? 0 : 1;
    }
    if (mode=='z') assert(reads==1 && writes==1 && gPadUnsaved.lost);
    else assert(!gPadUnsaved.lost && !writes);
    if (mode=='a') assert(!reads);
    if (mode=='v') assert(reads==1);
    assert(ok);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'check'
            subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-I',root/'package',
                            '-x','c++','-','-o',exe], input=code, text=True, check=True)
            for mode in ('valid','zero','unreadable','bad','no-marker','absent-attention','clean'):
                with self.subTest(mode=mode):
                    self.assertEqual(subprocess.run([exe,mode], timeout=5).returncode, 0)
