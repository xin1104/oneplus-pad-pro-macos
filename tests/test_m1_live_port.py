# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the OPD2404 role-none sample and hot-plug races against the compiled driver."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PortPolicy(unittest.TestCase):
    def test_initialized_but_detached(self):
        usb = (ROOT/'package/PadUsbDwc3.cpp').read_text()
        start = usb.index('extern "C" bool opd2404_usb_active(')
        if 'extern "C" uint32_t opd2404_usb_m1_blockers(' in usb:
            start = usb.index('extern "C" uint32_t opd2404_usb_m1_blockers(')
        body = usb[start:usb.index('extern "C" bool opd2404_usb_device_enumerated(',start)]
        stats_start = usb.index("static uint32_t gBoardUcsiGen") if "static uint32_t gBoardUcsiGen" in usb else usb.index("static void ucsiStats() {")
        stats_end = usb.index("\n}\n", usb.index("static void ucsiStats() {", stats_start)) + 3
        stats = usb[stats_start:stats_end]
        fixture = r'''
#include <cassert>
#include <cstdint>
#include <initializer_list>
[[maybe_unused]] constexpr unsigned kCurrent=0,kUcsiReady=9,kUcsiFailed=10;
[[maybe_unused]] constexpr int kRoleNone=0;
struct { unsigned state,version,status,cci,changes,errors,status_valid,connected,polling; } gUcsi{9,256,0,0,0,0,1,0,0};
uint32_t native_usb_stats[64]={12}, gUsbUsers=0,gRefresh=0;
bool gConnectionChanging=false,gM1Detached=false;
int gRoleWanted=0,gRoleApplied=0,gOtgHint=0,gVbusOn=0,gRoleOverride=0;
''' + stats + body + r'''
int main() {
    ucsiStats();
    assert(!opd2404_usb_active());
    for (int *p:{&gRoleWanted,&gRoleApplied,&gOtgHint,&gVbusOn,&gRoleOverride}) {
        for (int v:{-1,1,2}) { *p=v; assert(opd2404_usb_active()); }
        *p=0;
    }
    for (auto *p:{&gUsbUsers,&gRefresh}) {
        *p=1; assert(opd2404_usb_active()); *p=0;
    }
    gConnectionChanging=true; assert(opd2404_usb_active()); gConnectionChanging=false;
    for (auto *p:{&gUcsi.status_valid,&gUcsi.connected,&gUcsi.polling,&gUcsi.state,&gUcsi.status}) {
        auto val=*p;
        *p=(p==&gUcsi.status) ? (1u<<19) : (val?0:1);
        ucsiStats(); assert(opd2404_usb_active());
        *p=val; ucsiStats(); assert(!opd2404_usb_active());
    }
    for (uint32_t stage:{0u,1u,2u,11u,0xffffffffu}) {
        native_usb_stats[0]=stage;
        assert(opd2404_usb_active());
    }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/'port'
            subprocess.run([os.getenv('CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-x','c++','-','-o',exe],
                           input=fixture,text=True,check=True)
            subprocess.run([exe],cwd=tmp,check=True,timeout=5)


if __name__=='__main__':
    unittest.main()
