"""Host-only fixtures for the OPD2404 suspend and charging paths."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

HOST = r"""
#include <assert.h>
#include <string.h>
#include "PadRpmhSleepTcs.h"
#include "PadSmemSleepStats.h"
#include "PadUfsSleepPark.h"
#include "PadSvoocProto.h"
#include "PadWcdUsbss.h"
#include "PadChargePolicy.h"

static void put(uint8_t *p, uint32_t n) {
    for (unsigned i=0;i<4;i++) p[i]=(uint8_t)(n>>(8*i));
}
static void db_entry(uint8_t *e, const char *id, unsigned a, unsigned n) {
    memcpy(e,id,strlen(id)); put(e+16,a);
    if ((a>>16)==5) { e[20]=8; e[22]=(uint8_t)(n*8); }
}
static void rpmh(void) {
    uint8_t db[512]={0};
    PadSleepCatalog c;
    PadSleepPlan p;
    put(db+4,0x0c0330db); db[8]=3; db[14]=5;
    db[24]=5; db[26]=120; db[28]=216; db[30]=4;
    const char *arc[]={"xo.lvl","cx.lvl","mx.lvl","mmcx.lvl","ebi.lvl"};
    for (unsigned i=0;i<5;i++) db_entry(db+144+24*i,arc[i],0x30000+4*i,0);
    db_entry(db+264,"CN0",0x50000,0);
    db_entry(db+288,"SH1",0x50004,1);
    db_entry(db+312,"QP0",0x50008,2);
    db_entry(db+336,"REMOTE",0x5000c,3);
    db[366]=3; db[374]=2; db[382]=2;
    assert(!padSleepCatalog(db,143,&c) && !padSleepCatalog(db,381,&c));
    assert(padSleepCatalog(db,sizeof db,&c));
    assert(c.count==3 && !c.bcm[0].keep && c.bcm[1].keep && c.bcm[2].keep);
    c.bcm[1].wake=123;
    c.arc[PadCx].wake=7;
    assert(padSleepPlan(&c,false,&p));
    assert(p.sleep[0].used==7 && p.wake[0].used==6);
    assert(!p.sleep[0].cmd[0].data && p.sleep[0].cmd[1].data==(1u<<30));
    assert(p.wake[0].cmd[0].addr==0x50008 && p.wake[0].cmd[0].data==0x6000007b);
    assert(p.wake[0].cmd[2].data==3 && p.wake[0].cmd[3].data==7);
    assert(p.sleep[0].cmd[6].addr==0x30010);
    assert(padSleepPlan(&c,true,&p) && p.sleep[0].cmd[6].addr==0x3000c);
    db[4]=0; assert(!padSleepCatalog(db,sizeof db,&c)); db[4]=0xdb;
    db[284]=9; assert(!padSleepCatalog(db,sizeof db,&c));
    memset(&c,0,sizeof c);
    c.count=17;
    for (unsigned i=0;i<17;i++) {
        c.bcm[i].addr=0x50000+4*i; c.bcm[i].keep=true; c.bcm[i].vcd=(i>=15);
    }
    assert(padSleepPlan(&c,true,&p));
    assert(p.sleep[0].used==15 && p.sleep[1].used==2 && p.wake[1].used==2);
    assert(p.sleep[1].cmd[0].addr==0x5003c && !p.sleep[1].cmd[0].data);
    assert(p.sleep[0].cmd[14].data==(1u<<30) && p.sleep[1].cmd[1].data==(1u<<30));
    c.bcm[16].vcd=0; assert(!padSleepPlan(&c,true,&p));
    c.bcm[15].vcd=0; assert(!padSleepPlan(&c,true,&p));
    c.count=33; assert(!padSleepPlan(&c,true,&p));
}
static void smem(void) {
    uint8_t raw[33]={0}, *p=raw+1;
    PadSmemStats s;
    put(p,0x4450); put(p+4,99); put(p+8,100); put(p+16,50); put(p+24,500);
    assert(!padSmemDecode(p,31,199,&s) && !padSmemDecode(p,32,99,&s));
    assert(padSmemDecode(p,32,199,&s) && s.count==99 && s.ticks==599);
    put(p+16,120); assert(padSmemDecode(p,32,199,&s) && s.ticks==500);
    put(p+16,0); memset(p+24,255,8); assert(!padSmemDecode(p,32,199,&s));
}
typedef struct { unsigned mask,n,seq[24]; } Trace;
static bool step(void *p,enum PadParkStep op) {
    Trace *t=(Trace *)p;
    assert(t->n<24); t->seq[t->n++]=op;
    if (!(t->mask & (1u<<op))) return true;
    t->mask &= ~(1u<<op);
    return false;
}
static void park(void) {
    assert(padParkRoute(true,true,7,7,7)==PadRouteCoherent);
    assert(padParkRoute(true,true,7,0,7)==PadRouteMaintain);
    assert(padParkRoute(true,true,7,7,0x107)==PadRouteMaintain);
    assert(padParkRoute(true,true,7,7,8)==PadRouteUnsafe);
    assert(padParkRoute(true,true,7,7,0x10007)==PadRouteUnsafe);
    assert(padParkRoute(false,true,7,7,7)==PadRouteUnsafe);
    assert(padParkRoute(true,false,7,7,7)==PadRouteUnsafe);
    for (unsigned i=0;i<=PadQuarantine;i++) {
        Trace t; PadParkState s;
        memset(&s,0,sizeof s); memset(&t,0,sizeof t);
        t.mask=1u<<i;
        if (i==PadRestart) t.mask|=1u<<PadNop;
        bool ok=padUfsPark(&s,step,&t);
        assert(ok==(i>PadGate));
        if (!ok) { assert(!s.held && !s.failed); continue; }
        assert(s.gated && s.held && s.asleep && !padUfsPark(&s,step,&t));
        ok=padUfsUnpark(&s,step,&t);
        if (i==PadExit || i==PadNop || i==PadQuarantine) {
            assert(ok && !s.held && !s.failed && !s.asleep && t.seq[t.n-1]==PadThaw);
            if (i==PadQuarantine) {
                assert(t.n==11);
                for (unsigned j=0;j<10;j++) assert(t.seq[j]==j);
            } else assert(t.seq[t.n-3]==PadRestart && t.seq[t.n-2]==PadNop);
            assert(padUfsUnpark(&s,step,&t));
        } else {
            assert(!ok && s.held && s.failed && t.seq[t.n-1]==PadQuarantine);
            assert(!padUfsUnpark(&s,step,&t));
        }
    }
}
static void ports(void) {
    for (unsigned a=0;a<256;a++) for (unsigned b=0;b<256;b++) {
        PadWcdRoute r=routeDpdm((uint8_t)a,(uint8_t)b,true);
        assert(r.enable==((a & 0x60)|0x98) && r.select==((b & ~0x3cu)|0x28));
        r=routeDpdm(r.enable,r.select,false);
        assert(r.enable==((a & 0x60)|0x98) && r.select==((b & ~0x3cu)|0x14));
    }
    assert(padWallSink(0x202a0804) && padWallSink(0x200a0804));
    for (unsigned partner=0;partner<8;partner++) for (unsigned m=0;m<16;m++)
        assert(padWallSink((partner<<29)|(m<<19))==(partner<=1 && (m==1 || m==5)));
    for (unsigned m=0;m<16;m++)
        assert(padWallPort(2,0,m&1,m&2,m&4,m&8)==(m==1));
    for (int id=0;id<=17;id++) for (int sub=-1;sub<=5;sub++)
        assert(padWallPort(id,sub,true,false,false,false)==
               ((id==2 || (id>=5 && id<=9)) && sub>=0 && sub<=4));
}
static bool send(PadSvoocState *s, PadSvoocInputs *p, uint8_t cmd) {
    return padVoocStep(s,p,(uint8_t)(0x80|(cmd<<1)),2);
}
static void model(PadSvoocState *s, PadSvoocInputs *p, uint8_t id) {
    assert(send(s,p,5) && !padVoocIdentified(s));
    assert(send(s,p,(uint8_t)((id|0x80u)>>4)) && send(s,p,(uint8_t)(id&15u)) && s->model==id);
}
static void adapters(PadSvoocInputs *p) {
    const uint8_t cases[][3]={{0x2c,67,61},{0x6c,67,61},{0x4b,80,61},{0x3b,100,61},{0x14,65,59},
                              {0x1a,33,30},{0x6e,65,59},{0x51,125,61},{0x2b,66,60}};
    assert(!padVoocAdapterCap(0x13) && !padVoocAdapterWatts(0x6f));
    for (unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);i++) for (int first=0;first<2;first++) {
        const uint8_t id=cases[i][0];
        assert(padVoocAdapterWatts(id)==cases[i][1] && padVoocAdapterCap(id)==cases[i][2]);
        assert(padVoocAdapter67(id)==(cases[i][1]==67));
        PadSvoocState s;
        memset(&s,0,sizeof s);
        s.challenge=0x1234;
        assert(padVoocStep(&s,p,0x54,2) && s.reply==padVoocWire(6,true));
        if (first) model(&s,p,id);
        for (int n=1;n<=3;n++) {
            assert(send(&s,p,12) && !s.checked && s.checkTries==n && send(&s,p,0));
            for (int j=3;j>=0;j--) assert(send(&s,p,(0x2468>>(j*4))&15));
            assert(s.checked && !padVoocIdentified(&s));
        }
        PadSvoocState bad=s;
        assert(!send(&bad,p,12) && bad.phase==PadVoocGiveBack);
        assert(send(&s,p,13));
        for (int j=0;j<6;j++) assert(send(&s,p,0));
        assert(padVoocIdentified(&s)==first);
        if (!first) model(&s,p,id);
        assert(padVoocIdentified(&s) && send(&s,p,4) && !s.allowed);
        s.buckReady=true;
        assert(send(&s,p,4) && s.allowed && send(&s,p,2) && s.phase==PadVoocRun);
        for (int j=0;j<24;j++) assert(send(&s,p,3) && s.code<=cases[i][2]);
        assert(s.code==cases[i][2] && padVoocIdentified(&s));
        assert(!padVoocStep(&s,p,0x51,2));
    }
}
static void charge(void) {
    assert(kCode67W==61 && kScVbatOvp==0x2e && kScIbusOcp==0x2b && kScWatchdog==0x13);
    for (int temp=-300;temp<=800;temp++) {
        assert(opd2404_charge_float_mv(temp)<=(temp>=450?4130u:4455u));
        assert(opd2404_charge_request_code(temp)<=61);
    }
    assert(opd2404_charge_float_mv(449)==4455 && opd2404_charge_float_mv(450)==4130);
    PadChargeLimitState st;
    memset(&st,0,sizeof st);
    assert(!opd2404_charge_policy_evaluate(&st,80,80,250,9,9000,true).allow_charging);
    assert(!opd2404_charge_limit_eval(&st,79,80) && opd2404_charge_limit_eval(&st,76,80));
    assert(padScAdc12(0xab,0xcd)==0xbcd);
    PadPumpAdc a=padScAdc(2400,1600,3200,60);
    assert(a.vbus==9000 && a.ibus==3000 && a.vbat==4000 && a.dieDeciC==300);
    PadSvoocInputs p={true,true,true,true,false,50,250,4000,{a,a},false};
    assert(padPumpPowerMw(p.leg)==54000 && padVoocCeiling(&p)==61);
    {
        PadSvoocInputs q=p;
        q.cellMv=q.leg[0].vbat=4138; q.leg[1].vbat=7;
        assert(padVoocCeiling(&q)==61);
        q.leg[1].dieDeciC=950; assert(!padVoocCeiling(&q));
        q.leg[1]=a; q.leg[1].vbat=499; assert(padVoocCeiling(&q)==61);
        q.leg[1].vbat=500; assert(!padVoocCeiling(&q));
        q.leg[1].vbat=4550; assert(!padVoocCeiling(&q));
        q.leg[1].vbat=4138; q.leg[0].vbat=7; assert(!padVoocCeiling(&q));
    }
    p.leg[0].vbus=p.leg[1].vbus=8150;
    adapters(&p);
    PadSvoocState s;
    memset(&s,0,sizeof s);
    s.challenge = 0x1234;
    assert(padVoocStep(&s,&p,0xa8,2) && s.reply==0x3002 && !s.allowed);
    assert(send(&s,&p,5) && s.reply==0x2802 && send(&s,&p,2) && send(&s,&p,12));
    assert(send(&s,&p,12) && send(&s,&p,0));
    PadSvoocState bad=s;
    for (int i=3;i>=0;i--) {
        unsigned nibble=(0x2468>>(4*i))&15;
        assert(send(&s,&p,nibble));
        assert(send(&bad,&p,nibble^2)==(i!=0));
    }
    assert(s.checked && !bad.checked && padVoocAdapterVerified(&s) && !padVoocIdentified(&s));
    assert(send(&s,&p,13));
    const unsigned rows[]={15,104,15,44,15,10};
    for (int i=0;i<6;i++) {
        assert(!s.curveSent && send(&s,&p,0) && s.reply==padVoocWire(rows[i],false));
    }
    assert(padVoocIdentified(&s) && send(&s,&p,4) && !s.allowed);
    bad=s;
    assert(!send(&bad,&p,2));
    s.buckReady=true;
    assert(send(&s,&p,4) && s.allowed && s.reply==0x7002 && s.predata==0x2002);
    assert(padVoocStep(&s,&p,0x44,2) && s.reply==0x3801);
    p.cellMv=3900;
    assert(s.model==0x2c && send(&s,&p,1) && s.predata==padVoocWire(padVoocBits(59),false));
    assert(send(&s,&p,2) && s.phase==PadVoocRun && !s.code);
    p.leg[0].vsys=4100;
    assert(send(&s,&p,1) && s.predata==padVoocWire(padVoocBits(19),false));
    p.leg[0].vsys=0;
    assert(padVoocStep(&s,&p,0x41,2) && s.predata==padVoocWire(padVoocBits(22),true));
    for (unsigned high=0;high<2;high++) {
        PadSvoocInputs q=p;
        q.leg[0].vbus=q.leg[1].vbus=high ? 10500 : 7400;
        assert(send(&s,&q,1) && s.predata==padVoocWire(padVoocBits(high ? 125 : 0),false));
    }
    for (unsigned j=0;j<100;j++) assert(send(&s,&p,3) && s.code==61);
    for (unsigned i=0;i<2;i++) {
        PadSvoocInputs q=p;
        q.leg[i].dieDeciC=0; assert(padVoocCeiling(&q)==61);
        q.leg[i].dieDeciC=850; assert(padVoocCeiling(&q)==30);
        q.leg[i].dieDeciC=950; assert(!padVoocCeiling(&q));
        q=p; q.leg[1-i].ibus=1000;
        q.leg[i].ibus=4500; assert(padVoocCeiling(&q)==30);
        q.leg[i].ibus=4501; assert(!padVoocCeiling(&q));
        q=p; q.cellMv=4150; // 6 A input, about 12 A on the cell side.
        q.leg[i].vbat=4400; assert(padVoocCeiling(&q)==61);
        q.leg[i].vbat=4459; assert(padVoocCeiling(&q)==61);
        q.leg[i].vbat=4460; assert(padVoocCeiling(&q)==15);
        q.leg[i].vbat=4470; assert(padVoocCeiling(&q)==15);
        q.leg[i].vbat=4549; assert(padVoocCeiling(&q)==15);
        q.leg[i].vbat=4550; assert(!padVoocCeiling(&q));
        q=p; q.leg[i].vbat=q.cellMv+450; assert(padVoocCeiling(&q)==61);
        ++q.leg[i].vbat; assert(!padVoocCeiling(&q));
        q.leg[i].vbat=q.cellMv-450; assert(padVoocCeiling(&q)==61);
        --q.leg[i].vbat; assert(!padVoocCeiling(&q));
        q.cellMv=q.leg[1-i].vbat=3500;
        q.leg[i].vbat=3100; assert(padVoocCeiling(&q)==61);
        --q.leg[i].vbat; assert(!padVoocCeiling(&q));
        q=p; q.leg[1].ibus=3500; assert(padVoocCeiling(&q)==61);
        q=p; q.leg[i].vbus+=500; assert(padVoocCeiling(&q)==61);
        q.leg[i].vbus+=100; assert(padVoocCeiling(&q)==61);
        ++q.leg[i].vbus; assert(!padVoocCeiling(&q));
    }
    for (unsigned i=0;i<10;i++) {
        PadSvoocInputs q=p;
        switch (i) {
            case 0: q.wall=false; break;
            case 1: q.limitOk=false; break;
            case 2: q.fresh=false; break;
            case 3: q.dual=false; break;
            case 4: q.fault=true; break;
            case 5: q.tempDeciC=150; break;
            case 6: q.tempDeciC=481; break;
            case 7: q.cellMv=4455; q.leg[0].vbat=q.leg[1].vbat=4400; break;
            case 8: q.leg[1].ibus=3501; break;
            case 9: q.leg[1].vbus=11001; break;
        }
        PadSvoocState t=s;
        assert(!send(&t,&q,3) && t.phase==PadVoocGiveBack && !t.code && !send(&t,&p,3));
    }
    p.tempDeciC=430;
    // 运行期温控降档（43.0 C -> 45 档）：cmd==1 连续 5 帧回复全 1 (0x7f) 且不写 predata，第 6 帧恢复正常电压；随后 cmd==3 平滑降档为 45。
    for (unsigned n=0;n<5;n++) {
        assert(send(&s,&p,1) && s.reply==padVoocWire(0x7fu,false) && !s.predata);
    }
    assert(send(&s,&p,1) && s.predata!=0);
    assert(send(&s,&p,3) && s.code==45 && !s.changePolls);
    assert(send(&s,&p,1) && s.predata!=0);
    // 同一会话内电流上限单调递减，温度短暂回落至 35.0 C 时维持 45 档不向上回弹乒乓发 0x7f
    p.tempDeciC=350;
    assert(send(&s,&p,1) && s.predata!=0 && !s.changePolls);
    assert(send(&s,&p,3) && s.code==45);
    // 继续升温至 45.5 C（电芯电压 < 4130 mV）：保持 SUPERVOOC 协议平滑降档为 30。
    p.tempDeciC=455;
    for (unsigned n=0;n<5;n++) {
        assert(send(&s,&p,1) && s.reply==padVoocWire(0x7fu,false) && !s.predata);
    }
    assert(send(&s,&p,1) && s.predata!=0);
    assert(send(&s,&p,3) && s.code==30 && !s.changePolls);
    assert(send(&s,&p,1) && s.predata!=0);
    // TXDATA_WR_FAIL_FLAG(0x08) 与 0x10 伴随 RX_DONE(0x02) 时照常解帧，0x40 仍拒绝。
    assert(padVoocStep(&s,&p,0x86,0x0a) && s.code==30);
    assert(padVoocStep(&s,&p,0x86,0x12) && s.code==30);
    assert(!padVoocStep(&s,&p,0x86,0x42));
    // VOOC30_HEAD (3) 同步期标准/移位帧头兼容 + 高电量/近浮充阶梯降流。
    {
        PadSvoocInputs q=p; q.tempDeciC=250;
        q.soc=75; assert(padVoocCeiling(&q)==40);
        q.soc=85; assert(padVoocCeiling(&q)==30);
        q.soc=90; assert(!padVoocCeiling(&q));
        q.soc=50; q.cellMv=4400; q.leg[0].vbat=q.leg[1].vbat=4400;
        assert(padVoocCeiling(&q)==30);
        // 45~48 C 高电量温热段（例如 72% 电量、带载 4.18V）：先平滑降流至 15 档而非硬切，>=4.35V 才停泵。
        q.tempDeciC=455; q.cellMv=4180; q.leg[0].vbat=q.leg[1].vbat=4180;
        assert(padVoocCeiling(&q)==15);
        q.cellMv=4350; q.leg[0].vbat=q.leg[1].vbat=4350;
        assert(!padVoocCeiling(&q));
        PadSvoocState v3;
        memset(&v3,0,sizeof v3);
        assert(padVoocStep(&v3,&p,0x68,2) && v3.phase==PadVoocHello && v3.reply==padVoocWire(6,false));
        memset(&v3,0,sizeof v3);
        assert(padVoocStep(&v3,&p,0x34,2) && v3.phase==PadVoocHello && v3.reply==padVoocWire(6,true));
    }
    memset(&s,0,sizeof s);
    assert(send(&s,&p,4) && send(&s,&p,5) && send(&s,&p,7) && !send(&s,&p,7));
    memset(&s,0,sizeof s); assert(!send(&s,&p,3));
    // 两段式 cmd==2 调压（delta=290 前 10 次请求降压，第 11 次放行进入 PadVoocRun）且 !code 时重发 cmd==2 不中止
    {
        PadSvoocInputs q=p;
        q.tempDeciC=250; q.soc=50; q.cellMv=4000;
        q.leg[0].vbat=q.leg[1].vbat=4000;
        q.leg[0].vbus=q.leg[1].vbus=8290;
        PadSvoocState a;
        memset(&a,0,sizeof a);
        a.phase=PadVoocAdjust; a.checked=true; a.curveSent=true; a.allowed=true; a.buckReady=true; a.model=0x6c;
        for (int n=1;n<=10;n++) {
            assert(send(&a,&q,2) && a.phase==PadVoocAdjust && a.reply==padVoocWire(2,false));
        }
        assert(send(&a,&q,2) && a.phase==PadVoocRun && a.reply==padVoocWire(6,false) && a.askVbusCount==11);
        assert(send(&a,&q,2) && a.phase==PadVoocRun && a.reply==padVoocWire(6,false) && a.askVbusCount==12);
        assert(send(&a,&q,3) && a.code==61 && a.askCurrentCount==1);
        assert(!send(&a,&q,2));
    }
}
int main(void) { rpmh(); smem(); park(); ports(); charge(); return 0; }
"""


WCD = r"""
#include "PadWcdUsbss.h"
#include <cassert>
struct {
    bool lock=true, pumpOwned, audioOwned, altHpd, trained, phyAuxReady, wcdLastOri;
    uint8_t wcdR403, wcdR404;
} gDp;
bool locked,failAll,readback;
unsigned writes,failAt;
uint8_t regs[0x420];
void IOLockLock(bool) {assert(!locked); locked=true;}
void IOLockUnlock(bool) {assert(locked); locked=false;}
bool wcdReadReg(uint16_t reg,uint8_t &v) {
    assert(locked);
    v=regs[reg];
    if (readback) v^=reg==0x403 ? 7 : 3; // unrelated readback bits
    if (reg==0x404) readback=false;
    return true;
}
bool wcdWriteReg(uint16_t reg,uint8_t v) {
    assert(locked);
    if (++writes==failAt || failAll) return false;
    if (reg==0x404) assert((regs[0x403]&0x98)==0x80);
    if (reg==0x419) {assert((regs[0x403]&0x98)==0x98 && v==0x0d); readback=true;}
    regs[reg]=v;
    return true;
}
@ROUTE@
int main() {
    regs[0x403]=0x60;
    assert(!opd2404_wcd_route_dpdm(true) && !writes);
    assert(opd2404_wcd_usb_host() && regs[0x403]==0xf8 && regs[0x404]==0x14);
    regs[0x403]=0x07;
    assert(opd2404_wcd_route_dpdm(true) && gDp.pumpOwned && regs[0x404]==0x28);
    assert(opd2404_wcd_route_dpdm(false) && !gDp.pumpOwned);
    regs[0x403]=0; writes=0;
    assert(opd2404_wcd_route_dpdm(true) && writes==4 && regs[0x419]==0x0d);
    assert(gDp.pumpOwned && gDp.wcdR403==0x9f && gDp.wcdR404==0x2b && !opd2404_wcd_usb_host());
    assert(opd2404_wcd_route_dpdm(false) && !gDp.pumpOwned && regs[0x404]==0x14);
    for (failAt=1;failAt<=4;failAt++) {
        writes=0;
        assert(!opd2404_wcd_route_dpdm(true) && !gDp.pumpOwned && regs[0x404]==0x14);
    }
    failAt=0; failAll=true;
    assert(!opd2404_wcd_route_dpdm(true) && gDp.pumpOwned && !opd2404_wcd_usb_host());
    failAll=false;
    assert(opd2404_wcd_route_dpdm(false) && !gDp.pumpOwned && !locked);
}
"""


# Exercise the production GLINK decision and its command queue. The fake bus
# separates acknowledgements from measurements, including across a reconnect.
GLINK = r"""
#include "PadBattery.h"
#include "PadSvoocProto.h"
#include "PadWcdUsbss.h"
#include <cassert>
constexpr unsigned kUsbSet=0x33, kUsbPropIcl=5, kBatterySet=0x31, kBattPropFv=8;
constexpr unsigned kBattPropPdConfig=25, kBattPropQcConfig=26, kBattPropChgEnable=24, kHvIdle=0, kMillisecondScale=1;
constexpr unsigned kBattPropFcc=9, kHvDropIcl=1, kHvWait9V=2, kHvActive9V=3, kHvFallback5V=4;
struct SetCmd { uint32_t op,id,value; };
struct Session {
    PadChargerState chg;
    SetCmd activeCmd, cmdQueue[16];
    uint8_t cmdHead,cmdTail;
    bool changed,cmdWaiting,otgOnline,otgInitPending,weSuspendedCharger,bypassActive,fastPollNeeded;
    uint32_t fastPollMs,attachPolls,hvWaitPolls;
    bool fccInitialized;
    @FIELDS@
};
unsigned generation=1, partner=0x202a0804;
int fastchgEnabled=1;
extern int opd2404_charge_limit_pct __attribute__((weak));
bool data, dp, live, available=true, identified, ready;
bool opd2404_svooc_retry() {return true;}
uint64_t now=200;
uint64_t mach_absolute_time() {return now;}
void clock_interval_to_deadline(unsigned t,unsigned,uint64_t *d) {*d=now+t;}
void absolutetime_to_nanoseconds(uint64_t t,uint64_t *n) {*n=t*1000000;}
#define OPTIONAL __attribute__((weak))
OPTIONAL bool qcom_ucsi_connection(uint32_t *g,uint32_t *st);
OPTIONAL bool qcom_ucsi_ready();
bool ucsiReady=true;
OPTIONAL bool opd2404_usb_active();
OPTIONAL bool opd2404_usb_device_enumerated();
OPTIONAL bool opd2404_dp_is_active();
OPTIONAL bool opd2404_sc8547_eval_policy(int,int,uint8_t,uint32_t,uint32_t);
#ifdef TEST_MISSING_OPTIONAL
struct AbsentHook {
    bool operator&() const { return false; }
    template <typename... Args> void operator()(Args...) const { assert(false && "absent hook called"); }
};
struct AbsentThermal {
    bool operator&() const { return false; }
    int32_t &operator[](int) const {
        static int32_t dummy = 0;
        assert(false && "absent thermal read");
        return dummy;
    }
};
static const AbsentHook opd2404_sc8547_on_unplug{};
static const AbsentHook opd2404_clamshell_reevaluate{};
static const AbsentThermal opd2404_thermal_now{};
#else
OPTIONAL void opd2404_sc8547_on_unplug(int,int);
OPTIONAL void opd2404_clamshell_reevaluate();
extern int32_t opd2404_thermal_now[5] OPTIONAL;
#endif
OPTIONAL bool opd2404_sc8547_set_pdqc_config();
bool opd2404_svooc_stopped(bool) {return !live;}
bool opd2404_svooc_available() {return available && !live;}
int lastInTemp=0;
bool opd2404_svooc_update(const PadSvoocInputs *in,PadChargerState *out) {
    lastInTemp=in ? in->tempDeciC : 0;
    live=in && in->dual && in->wall && in->fresh && in->limitOk;
    if (out) out->voocIdentified = live && identified;
    ready=live && in->buckReady;
    if (ready) {out->mode=PadModeSupervooc; out->pumpIbusMa=3000; out->adapterRatedWatts=67;}
    return live;
}
@CONTROL@
int opd2404_charge_limit_pct=80;
OPTIONAL bool qcom_ucsi_connection(uint32_t *g,uint32_t *st) {*g=generation; *st=partner; return true;}
OPTIONAL bool qcom_ucsi_ready() {return ucsiReady;}
OPTIONAL bool opd2404_usb_active() {return true;}
OPTIONAL bool opd2404_usb_device_enumerated() {return data;}
OPTIONAL bool opd2404_dp_is_active() {return dp;}
OPTIONAL bool opd2404_sc8547_eval_policy(int,int,uint8_t,uint32_t,uint32_t) {return true;}
OPTIONAL bool opd2404_sc8547_set_pdqc_config() {return !live;}
#ifndef TEST_MISSING_OPTIONAL
int32_t opd2404_thermal_now[5] = {};
unsigned unplugNotifyCalls = 0, clamshellReevalCalls = 0;
OPTIONAL void opd2404_sc8547_on_unplug(int, int) { ++unplugNotifyCalls; }
OPTIONAL void opd2404_clamshell_reevaluate() { ++clamshellReevalCalls; }
#endif
static PadBatteryReading wall() {
    PadBatteryReading r{};
    r.valid=(1u<<FieldCount)-1;
    auto *v=r.value;
    v[Online]=v[Present]=v[Status]=1; v[Capacity]=5500;
    v[Temperature]=2500; v[Voltage]=3900000; v[UsbVoltage]=5000000;
    v[UsbLimit]=1000000; v[AdapterType]=2; v[BatteryVoltageMax]=4455000;
    return r;
}
static void request(Session &s, PadBatteryReading &r) {
    s.pollStart=100;
    assert(pumpControl(&s,r,false) && s.pumpAttempt && !live);
    assert(s.cmdTail==2 && s.cmdQueue[0].value==1000000 && s.cmdQueue[1].value==4455000);
    s.activeCmd=s.cmdQueue[0]; s.cmdHead=s.cmdTail;
    identified=false;
    pumpAck(&s,true);
    assert(pumpControl(&s,r,false) && live && !s.pumpIcl && s.cmdTail==2);
    identified=true;
    assert(pumpControl(&s,r,false) && live && s.pumpIcl && s.cmdTail==3);
    assert(s.pumpDeadline==now+1500 && s.fastPollMs==20);
    assert(s.cmdQueue[2].id==kUsbPropIcl && s.cmdQueue[2].value==0);
    live=false;
    s.activeCmd=s.cmdQueue[2]; s.cmdHead=s.cmdTail;
    r.value[UsbLimit]=0;
    assert(pumpControl(&s,r,false) && !live);
}
int main() {
    for (int mode=0;mode<9;mode++) {
        Session s{}; s.pollStart=100; auto r=wall();
        data=mode==0; dp=mode==1; available=mode!=2;
        if (mode==3) r.value[Capacity]=8000;
        if (mode==4) r.value[Temperature]=4850;
        if (mode==5) r.valid &= ~(1u<<AdapterType);
        if (mode==6) r.value[AdapterType]=17;
        if (mode==7) r.value[Current]=-13500001;
        assert(!pumpControl(&s,r,mode==8) && !s.cmdTail && !live);
    }
    {
        Session t{}; t.pollStart=100; auto wallPd=wall();
        wallPd.value[AdapterType]=6; wallPd.value[AdapterSubtype]=2;
        wallPd.value[UsbVoltage]=9000000; wallPd.value[UsbMax]=3000000;
        assert(pumpControl(&t,wallPd,false) && t.cmdTail==2 && !t.pumpAttempt);
        assert(t.cmdQueue[1].id==kBattPropPdConfig && t.cmdQueue[1].value==5000);
        t.cmdHead=t.cmdTail; wallPd.value[UsbVoltage]=5000000;
        assert(pumpControl(&t,wallPd,false) && t.cmdQueue[2].value==2000000);
        t.activeCmd=t.cmdQueue[2]; pumpAck(&t,false);
        assert(!t.pumpAttempt && !live);
    }
    const PadVoocFault retryable[]={PadVoocTimeout,PadVoocArm,PadVoocFrame};
    for (const auto fault : retryable) {
        Session t{}; auto r=wall();
        t.pumpGeneration=generation;
        for (unsigned retry=0;retry<3;++retry) {
            t.chg.voocFault=fault;
            pumpStop(&t);
            if (retry==2) { assert(!t.retryAt && t.pumpFailed); break; }
            assert(t.retryAt==now+(1000u<<retry));
            now=t.retryAt-1; t.pollStart=now-1;
            assert(!pumpControl(&t,r,false) && t.pumpFailed);
            ++now;
            assert(pumpControl(&t,r,false) && t.pumpAttempt && !t.retryAt);
            assert(t.chg.voocRetries==retry+1);
            t.cmdHead=t.cmdTail;
        }
        now=200;
    }
    {
        Session t{};
        t.chg.voocFault=PadVoocProtection;
        pumpStop(&t); assert(!t.retryAt);
        t.chg.voocFault=PadVoocArm; t.prepareSleep=true;
        pumpStop(&t); assert(!t.retryAt);
    }
    {
        Session t{}; t.pollStart=100; auto r=wall();
        r.value[AdapterSubtype]=4; r.value[UsbVoltage]=9000000;
        assert(pumpControl(&t,r,false) && !t.pumpAttempt && t.cmdTail==2);
        assert(t.cmdQueue[0].id==kUsbPropIcl && t.cmdQueue[0].value==500000);
        assert(t.cmdQueue[1].id==kBattPropQcConfig && t.cmdQueue[1].value==5000);
        assert(t.chg.qcRequestedMv==5000);
        t.cmdHead=t.cmdTail; r.value[UsbVoltage]=5000000; r.value[UsbLimit]=500000;
        assert(pumpControl(&t,r,false) && t.pumpAttempt && !live);
        t.activeCmd=t.cmdQueue[2]; t.cmdHead=t.cmdTail; pumpAck(&t,true);
        assert(pumpControl(&t,r,false) && live);
        pumpStop(&t);
    }
    // Classification timer expired, still waiting for the first valid ICL.
    // Only after a failed probe or outside the direct-charge range may QC/PD start.
    for (int mode=0;mode<3;mode++) {
        Session t{}; auto r=wall();
        t.classifyUntil=1; t.pollStart=100; t.attachPolls=2;
        r.value[AdapterType]=mode==2 ? 6 : 2;
        r.value[AdapterSubtype]=mode==1 ? 4 : 0;
        r.valid &= ~(1u<<UsbLimit);
        assert(!pumpControl(&t,r,false) && t.pumpCandidate);
        evaluateFastCharge(&t,r);
        assert(!t.chg.qcDetectSent && t.chg.hvStage==kHvIdle);
        t.cmdHead=t.cmdTail; r.valid |= 1u<<UsbLimit; r.value[UsbLimit]=500000;
        if (mode==2) r.value[Temperature]=1400;
        else t.pumpFailed=true;
        assert(!pumpControl(&t,r,false));
        evaluateFastCharge(&t,r);
        if (!mode) assert(t.chg.qcDetectSent);
        else {
            assert(t.chg.hvStage==kHvDropIcl);
            t.cmdHead=t.cmdTail;
            evaluateFastCharge(&t,r);
            assert(t.chg.hvStage==kHvWait9V && t.cmdQueue[t.cmdHead].value==9000);
        }
    }
    for (int mode=0;mode<6;mode++) {
        Session s{}; auto r=wall(); request(s,r);
        pumpAck(&s,mode!=0);
        if (mode==1) r.value[BatteryVoltageMax]=4456000;
        if (mode==2) r.valid &= ~(1u<<BatteryVoltageMax);
        if (mode==3) generation++;
        if (mode==4) s.chg.cmdErr++;
        if (mode==5) r.value[Temperature]=4850;
        pumpControl(&s,r,false);
        assert(!live && s.pumpFailed && !s.pumpAttempt);
    }
    for (int mode=0;mode<5;mode++) {
        Session t{}; auto r=wall(); request(t,r); pumpAck(&t,true);
        if (mode==0) r.value[UsbLimit]=1500000;
        if (mode==1) r.value[UsbCurrent]=200000;
        if (mode==2) r.value[UsbCurrent]=-5001;
        if (mode==3) r.value[UsbCurrent]=5001;
        if (mode==4) r.valid &= ~(1u<<UsbCurrent);
        now=t.pumpDeadline-1; t.pollStart=now-1;
        assert(pumpControl(&t,r,false) && live && !ready && t.fastPollMs==20 && t.pumpAttempt);
        ++now;
        pumpControl(&t,r,false);
        assert(!live && t.pumpFailed && !t.pumpAttempt && t.chg.voocFault==PadVoocBuck);
        now=200;
    }
    Session s{}; auto r=wall(); request(s,r); pumpAck(&s,true);
    r.value[UsbCurrent]=200000;
    assert(pumpControl(&s,r,false) && live && !ready && s.pumpAttempt && s.fastPollMs==20);
    now+=20; r.value[UsbCurrent]=500;
    assert(pumpControl(&s,r,false) && ready && s.chg.mode==9 && s.chg.adapterRatedWatts==67);
    for (int ua=-5000;ua<=5000;ua+=10000) {
        r.value[UsbCurrent]=ua;
        assert(pumpControl(&s,r,false) && ready && s.fastPollMs==80);
    }
    s.prepareSleep=true; r.value[UsbVoltage]=8300000;
    assert(pumpControl(&s,r,false) && !live && !s.sleepSafe && s.cmdTail==4);
    assert(s.cmdQueue[3].id==kBattPropQcConfig && s.cmdQueue[3].value==5000);
    s.cmdHead=s.cmdTail;
    r.value[UsbVoltage]=5000000;
    assert(pumpControl(&s,r,false) && !s.sleepSafe && s.cmdTail==6);
    assert(s.cmdQueue[4].value==0xffffffffu && s.cmdQueue[5].value==500000);
    s.activeCmd=s.cmdQueue[5]; s.cmdHead=s.cmdTail; pumpAck(&s,true);
    assert(pumpControl(&s,r,false) && !s.sleepSafe);
    s.cmdHead=s.cmdTail; r.value[UsbLimit]=500000;
    assert(pumpControl(&s,r,false) && s.sleepSafe && !s.pumpIcl);
    s={}; r=wall(); request(s,r); pumpAck(&s,true);
    assert(pumpControl(&s,r,false) && live);
    assert(pumpControl(&s,r,true) && !live);
    assert(s.cmdQueue[3].value==0xffffffffu && s.cmdQueue[4].value==500000);
    r.value[UsbVoltage]=r.value[Online]=0;
    s.activeCmd=s.cmdQueue[4]; s.cmdHead=s.cmdTail; pumpAck(&s,true);
    pumpControl(&s,r,false);
    assert(!s.recovering && !s.pumpIcl);
    s={}; r=wall(); request(s,r); pumpAck(&s,true);
    assert(pumpControl(&s,r,false) && live);
    r.value[Capacity]=8000; r.value[ChargerEnabled]=1;
    assert(pumpControl(&s,r,false) && !live && s.weSuspendedCharger);
    assert(s.cmdQueue[3].id==kBattPropChgEnable && !s.cmdQueue[3].value);
    s.cmdHead=s.cmdTail; r.value[Online]=r.value[UsbVoltage]=0;
    assert(pumpControl(&s,r,true) && s.cmdQueue[4].value==0xffffffffu && s.cmdQueue[5].value==500000);
    s.activeCmd=s.cmdQueue[5];s.cmdHead=s.cmdTail;pumpAck(&s,true);
    pumpControl(&s,r,true);
    assert(!s.pumpIcl && !s.recovering);
    s={}; r=wall(); r.value[UsbLimit]=0; s.pollStart=100;
    assert(pumpControl(&s,r,false) && s.recovering && s.cmdQueue[0].value==0xffffffffu && s.cmdQueue[1].value==500000);
    // 纯 PD 9V 不强制打回 5V 盲试 VOOC
    s={}; r=wall(); s.pollStart=100;
    r.value[AdapterType]=6; r.value[AdapterSubtype]=0; r.value[UsbVoltage]=9000000; r.value[UsbMax]=3000000;
    assert(!pumpControl(&s,r,false) && s.pumpFailed && !s.cmdTail);
    // 外部 iclZero + 9V（安全窗 <=9600mV）不锁死 ICL=0（0.1W）
    s={}; r=wall(); s.pollStart=100;
    r.value[AdapterType]=6; r.value[AdapterSubtype]=0; r.value[UsbVoltage]=9000000; r.value[UsbLimit]=0;
    assert(pumpControl(&s,r,false) && s.recovering && s.recoverFromExternalIclZero);
    assert(s.cmdTail==2 && s.cmdQueue[0].id==kUsbPropIcl && s.cmdQueue[0].value==0xffffffffu &&
           s.cmdQueue[1].id==kUsbPropIcl && s.cmdQueue[1].value==500000);
    // 真机 PM8550B 挂起主充时 UsbLimit 维持 pumpHoldUa 且 UsbCurrent==0：应确认 buckReady 进入 SUPERVOOC
    s={}; r=wall(); request(s,r); pumpAck(&s,true);
    r.value[UsbLimit]=1000000; r.value[UsbCurrent]=0;
    assert(pumpControl(&s,r,false) && ready && s.chg.mode==9 && s.chg.adapterRatedWatts==67);
    // 主充主动挂起（AP_INPUT_SUSPEND）后 ADSP 上报 Online=0 且 AdapterType=0 时，同代墙充不误判 PadVoocPort
    live=false; s={}; r=wall(); request(s,r); pumpAck(&s,true);
    r.value[Online]=0; r.value[AdapterType]=0; r.value[AdapterSubtype]=0;
    r.value[UsbLimit]=1000000; r.value[UsbCurrent]=0; r.value[UsbVoltage]=5230000;
    assert(pumpControl(&s,r,false) && ready && s.chg.mode==PadModeSupervooc && s.chg.adapterRatedWatts==67);
    assert(s.chg.voocFault==PadVoocOk);
    r.value[UsbVoltage]=8500000;
    assert(pumpControl(&s,r,false) && ready && s.chg.mode==PadModeSupervooc && s.chg.voocFault==PadVoocOk);
    // 半途切换为主机数据口（AdapterType=17）须立即停泵退出
    r.value[AdapterType]=17;
    assert(pumpControl(&s,r,false) && !live && !s.pumpAttempt && s.pumpFailed && s.chg.voocFault==PadVoocPort);
    // 物理拔线（UsbVoltage=0）须立即退出直充并允许恢复退出 recovering/pumpIcl
    live=false; s={}; r=wall(); request(s,r); pumpAck(&s,true);
    r.value[Online]=0; r.value[AdapterType]=0; r.value[UsbLimit]=1000000; r.value[UsbCurrent]=0; r.value[UsbVoltage]=8500000;
    assert(pumpControl(&s,r,false) && ready && s.chg.mode==PadModeSupervooc);
    r.value[UsbVoltage]=0;
    assert(pumpControl(&s,r,false) && !live && !s.pumpAttempt && s.recovering);
    assert(s.cmdQueue[3].value==0xffffffffu && s.cmdQueue[4].value==500000);
    s.activeCmd=s.cmdQueue[4]; s.cmdHead=s.cmdTail; pumpAck(&s,true);
    pumpControl(&s,r,false);
    assert(!s.recovering && !s.pumpIcl);
    // UCSI 未进入稳态时不抢跑，就绪后立即启动；且换代完成恢复后新代次自动解锁
    live=false; s={}; r=wall(); s.pollStart=100; ucsiReady=false;
    assert(pumpControl(&s,r,false) && !s.pumpAttempt && s.fastPollMs==50);
    ucsiReady=true;
    assert(pumpControl(&s,r,false) && s.pumpAttempt && s.pumpGeneration==generation);
    s.activeCmd=s.cmdQueue[0]; s.cmdHead=s.cmdTail; pumpAck(&s,true);
    identified=false;
    assert(pumpControl(&s,r,false) && live);
    ++generation;
    assert(!pumpControl(&s,r,false) && !live && s.pumpFailed && !s.pumpAttempt);
    assert(pumpControl(&s,r,false) && !s.pumpFailed && s.pumpAttempt && s.pumpGeneration==generation);
    // evaluateFastCharge 对 hwIcl==0 主动补发 ICL，并对 ChargerEnabled==0 自动恢复一次
    s={}; r=wall(); s.pollStart=100; s.pumpFailed=true; s.chg.appliedIclUa=2000000;
    r.value[AdapterType]=6; r.value[UsbVoltage]=9000000; r.value[UsbLimit]=0; r.value[UsbMax]=2000000;
    r.value[ChargerEnabled]=0;
    evaluateFastCharge(&s,r);
    bool sawChgEn=false, sawIcl=false;
    for (unsigned i=s.cmdHead; i<s.cmdTail; ++i) {
        if (s.cmdQueue[i].id==kBattPropChgEnable && s.cmdQueue[i].value==1u) sawChgEn=true;
        if (s.cmdQueue[i].id==kUsbPropIcl && s.cmdQueue[i].value>0u) sawIcl=true;
    }
    assert(sawChgEn && sawIcl);
    // USB-A 快充头在 CidStatus==1 或 6 秒冷却期内连续 2 次切 VBUS 复位后锁定 pumpFailed，平滑退回 9V QC，避免 10W/断连死循环
    live=false; s={}; r=wall(); s.pollStart=now; r.value[CidStatus]=1;
    assert(pumpControl(&s,r,false) && s.pumpAttempt);
    s.activeCmd=s.cmdQueue[0]; s.cmdHead=s.cmdTail; pumpAck(&s,true);
    identified=false;
    assert(pumpControl(&s,r,false) && live);
    // 第 1 次切 VBUS 复位：允许换代恢复 1 次
    r.value[Online]=0; r.value[UsbVoltage]=0;
    assert(!pumpControl(&s,r,false) && !live && !s.pumpAttempt && s.pumpResetFailures==1);
    r.value[Online]=1; r.value[UsbVoltage]=5000000; ++generation; s.pollStart=now;
    assert(pumpControl(&s,r,false) && !s.pumpFailed && s.pumpAttempt && s.pumpGeneration==generation);
    s.activeCmd=s.cmdQueue[s.cmdHead]; s.cmdHead=s.cmdTail; pumpAck(&s,true);
    assert(pumpControl(&s,r,false) && live);
    // 第 2 次切 VBUS 复位：累计满 2 次，锁定 pumpFailed，不再重启 VOOC，由 evaluateFastCharge 退回 9V QC
    r.value[Online]=0; r.value[UsbVoltage]=0;
    assert(!pumpControl(&s,r,false) && !live && !s.pumpAttempt && s.pumpResetFailures==2 && s.pumpFailed);
    r.value[Online]=1; r.value[UsbVoltage]=5000000; r.value[AdapterSubtype]=4; ++generation; s.pollStart=now;
    assert(!pumpControl(&s,r,false) && s.pumpFailed && !s.pumpAttempt && s.pumpGeneration==generation);
    s.classifyUntil=1; s.attachPolls=2; s.cmdHead=s.cmdTail;
    evaluateFastCharge(&s,r);
    assert(s.chg.hvStage==kHvDropIcl);
    // 冷却期过后且 CidStatus==0 真实物理拔线，彻底解锁 pumpFailed 与失败计数
    now+=6500; s.pollStart=now; r.value[Online]=0; r.value[UsbVoltage]=0; r.value[CidStatus]=0;
    assert(!pumpControl(&s,r,false) && !s.pumpFailed && s.pumpResetFailures==0);
    // 67W 稳态保持：锁存 pumpBuckLatched 后耐受高压纹波 UsbCurrent/VbusCollapse/14.8A 峰值与 APSD 漂移，
    // 但 UsbLimit 失控超过 pumpHoldUa 仍须立即报 PadVoocBuck 安全停泵。
    live=false; s={}; r=wall(); now=200; request(s,r); pumpAck(&s,true);
    r.value[UsbLimit]=1000000; r.value[UsbCurrent]=0;
    assert(pumpControl(&s,r,false) && ready && s.pumpBuckLatched && s.chg.mode==PadModeSupervooc);
    now=s.pumpDeadline+500; s.pollStart=now-10;
    r.value[UsbCurrent]=12000; r.value[VbusCollapse]=1; r.value[Current]=-14800000;
    r.value[AdapterType]=4; r.value[UsbVoltage]=8800000;
    assert(pumpControl(&s,r,false) && ready && s.chg.mode==PadModeSupervooc && !s.pumpFailed);
    r.value[UsbLimit]=1500000;
    assert(pumpControl(&s,r,false) && !live && !s.pumpAttempt && s.pumpFailed && s.chg.voocFault==PadVoocBuck);
    // 15 秒稳态门控：仅运行 5 秒即掉线时不得提前清零 pumpResetFailures；满 15 秒稳定运行后才清零。
    live=false; s={}; r=wall(); now=200; s.pumpResetFailures=1;
    request(s,r); pumpAck(&s,true);
    r.value[UsbLimit]=1000000; r.value[UsbCurrent]=0;
    assert(pumpControl(&s,r,false) && ready && s.pumpResetFailures==1 && s.pumpStableAt==now+15000);
    now+=5000; s.pollStart=now-10;
    assert(pumpControl(&s,r,false) && ready && s.pumpResetFailures==1);
    r.value[Online]=0; r.value[UsbVoltage]=0; r.value[CidStatus]=1;
    assert(pumpControl(&s,r,false) && !live && !s.pumpAttempt && s.recovering && s.pumpResetFailures==2 && s.pumpFailed);
    live=false; s={}; r=wall(); now=200; s.pumpResetFailures=1;
    request(s,r); pumpAck(&s,true);
    r.value[UsbLimit]=1000000; r.value[UsbCurrent]=0;
    assert(pumpControl(&s,r,false) && ready && s.pumpResetFailures==1 && s.pumpStableAt==now+15000);
    now+=15000; s.pollStart=now-10;
    assert(pumpControl(&s,r,false) && ready && s.pumpResetFailures==0 && s.pumpCooldownUntil==0);
    // 6 秒冷却期内发生真实物理拔线（CidStatus==0 且 TypecCcOrientation==0），立即清零失败计数并解锁重插快充。
    live=false; s={}; r=wall(); now=200; s.pumpResetFailures=2; s.pumpFailed=true;
    clock_interval_to_deadline(6000, kMillisecondScale, &s.pumpCooldownUntil);
    r.value[Online]=0; r.value[UsbVoltage]=0; r.value[CidStatus]=0; r.value[TypecCcOrientation]=0;
    s.pollStart=now;
    assert(!pumpControl(&s,r,false) && s.pumpResetFailures==0 && !s.pumpFailed && s.pumpCooldownUntil==0);
    // 直充温度跨档 2 次采样消抖：高电量（4.18V）下单拍 40.0->47.0->40.5 C 毛刺过滤不误停泵/降档，连续 2 拍 43.5 C 才确认降档；超 48.0 C 零延迟停泵。
    live=false; s={}; r=wall(); now=200; r.value[Temperature]=4000; r.value[Voltage]=4180000;
    request(s,r); pumpAck(&s,true);
    r.value[UsbLimit]=1000000; r.value[UsbCurrent]=0;
    assert(pumpControl(&s,r,false) && ready && lastInTemp==400);
    r.value[Temperature]=4700;
    assert(pumpControl(&s,r,false) && ready && lastInTemp==400 && s.tempStepStreak==1);
    r.value[Temperature]=4050;
    assert(pumpControl(&s,r,false) && ready && lastInTemp==405 && s.tempStepStreak==0);
    r.value[Temperature]=4350;
    assert(pumpControl(&s,r,false) && ready && lastInTemp==405 && s.tempStepStreak==1);
    assert(pumpControl(&s,r,false) && ready && lastInTemp==435 && s.tempStepStreak==0);
    r.value[Temperature]=4850;
    assert(pumpControl(&s,r,false) && !live && !s.pumpAttempt && s.pumpFailed);
}
"""


PHY = r"""
#include "PadSvoocProto.h"
#include "PadWcdUsbss.h"
#include <cassert>
constexpr unsigned kIOPMDriverAssertionCPUBit=1,kIOPMDriverAssertionLevelOn=255,kMillisecondScale=1;
bool asserted,held,routed,data;
unsigned now,generation,failedLeg=2;
unsigned tears,busReads,dischargeAt,liveReads;
uint8_t failPair,stuckSwitch;
uint8_t regs[2][256];
struct IOService {
    static IOService *getPMRootDomain() {static IOService root;return &root;}
    unsigned createPMAssertion(int,int,IOService *,const char *) {asserted=true;return 1;}
    void releasePMAssertion(unsigned) {asserted=false;}
};
void opd2404_cpuidle_latency_hold(uint32_t latency) {assert(latency<=44);held=true;}
void opd2404_cpuidle_latency_release() {held=false;}
bool opd2404_wcd_route_dpdm(bool on) {routed=on;return true;}
bool opd2404_wcd_pump_owned() {return routed;}
bool applyPdqcLocked() {return !routed;}
void adc(unsigned leg,unsigned addr,unsigned raw) {
    regs[leg][addr]=raw>>8; regs[leg][addr+1]=raw&255;
}
void IOSleep(unsigned t) {
    now+=t;
    if (dischargeAt && now>=dischargeAt) {
        assert(!routed);
        adc(0,0x15,1334); adc(1,0x15,1334);
    }
}
uint64_t mach_absolute_time() {return now;}
void clock_interval_to_deadline(unsigned t,unsigned,uint64_t *d) {*d=now+t;}
bool scReadReg(unsigned i,uint8_t reg,uint8_t &v) {
    v=regs[i][reg];
    if (reg==0x0d || reg==0x0e) ++liveReads;
    // Other switch bits can change, but a stuck enable bit must still fail.
    if (reg==7 || reg==0x2b) v ^= (reg==stuckSwitch ? 0x80 : 0x10);
    if (reg==0x0f) {assert(now>=25 && regs[i][0x11]==0x80); regs[i][reg]=0;}
    return i!=failedLeg;
}
bool scWriteReg(unsigned i,uint8_t reg,uint8_t v) {
    if (i==failedLeg) return false;
    if (reg==8) assert((v&0x1f)==0x0c);
    if (reg==0x0d) {assert(v==0x70); v=0x78;} // live comparator bits
    if (reg==7 && (v&128))
        assert(held && routed && asserted && !data && regs[i][0]==0x2e &&
               regs[i][5]==0xab && regs[i][8]==0x0c && regs[i][9]==0x13 &&
               regs[i][0x11]==0x80 && !regs[i][0x0f]);
    regs[i][reg]=v;
    return true;
}
bool scReadWord(unsigned i,uint8_t reg,uint16_t &w) {
    if (reg==failPair) return false;
    if (reg==0x0d || reg==0x0e) ++liveReads;
    w=regs[i][reg]|(regs[i][reg+1]<<8);
    if (reg==0x15) {
        ++busReads;
        if (tears) {--tears; ++regs[i][reg]; regs[i][reg+1]=0;}
    }
    return i!=failedLeg;
}
bool scWriteWord(uint8_t reg,uint16_t w) {
    return scWriteReg(0,reg,uint8_t(w)) && scWriteReg(0,reg+1,uint8_t(w>>8));
}
void phyInterruptEnable(bool) {}
extern int opd2404_charge_limit_pct __attribute__((weak));
#define OPTIONAL __attribute__((weak))
OPTIONAL bool opd2404_usb_active();
OPTIONAL bool opd2404_usb_device_enumerated();
OPTIONAL bool opd2404_dp_is_active();
OPTIONAL bool qcom_ucsi_connection(uint32_t *,uint32_t *);
OPTIONAL bool qcom_ucsi_power_source();
void IOLockLock(bool lock) {assert(lock);}
void IOLockUnlock(bool lock) {assert(lock);}
struct Sim {
    bool lock=true, ready=true, present[2]={true,true};
    uint8_t reg04[2]={}, reg07[2]={}, reg2b[2]={};
    uint32_t activePowerMw=0, activeSessionPeakMw=0, peakPowerMw=0;
    @STATE@
} gSc;
@DRIVER@
int opd2404_charge_limit_pct=80;
bool opd2404_usb_active() {return true;}
bool opd2404_usb_device_enumerated() {return data;}
bool opd2404_dp_is_active() {return false;}
bool qcom_ucsi_power_source() {return false;}
bool qcom_ucsi_connection(uint32_t *gen,uint32_t *st) {*gen=generation; *st=0x202a0804; return true;}
bool tick(unsigned cmd) {
    regs[0][0x2e]=0x80|(cmd<<1);
    regs[0][0x2f]=cmd ? 2 : 0;
    if (!serviceLocked()) {giveBackLocked();return false;}
    return true;
}
void prepare() {
    assert(!asserted && !held && !routed);
    failedLeg=2; dischargeAt=now=liveReads=busReads=0;
    data=false; gSc=Sim{}; memset(regs,0,sizeof regs);
    for (unsigned j=0;j<2;j++) {
        adc(j,0x15,1334); adc(j,0x1b,3200); adc(j,0x1f,0); adc(j,0x19,3280);
        regs[j][8]=0x0c; regs[j][0x0e]=0xd8; regs[j][0x0f]=0x40;
        gSc.lastR0f[j]=0x80;
    }
    gSc.input.wall=gSc.input.fresh=gSc.input.limitOk=gSc.input.dual=true;
    gSc.input.soc=50; gSc.input.tempDeciC=250; gSc.input.cellMv=4000;
    gSc.gaugeUntil=900; gSc.workerStarted=true;
}
void startMaster(unsigned busRaw) {
    assert(tick(4) && tick(5) && tick(2) && tick(12) && tick(12));
    for (unsigned j=0;j<5;j++) {
        regs[0][0x2e]=0x80 | ((j==4 ? 2 : 0)<<1);
        regs[0][0x2f]=2;
        assert(serviceLocked());
    }
    assert(gSc.phy.checked && tick(13));
    for (int j=0;j<6;j++) assert(tick(1));
    assert(tick(4) && !gSc.phy.allowed && !gSc.pumps);
    gSc.input.buckReady=true;
    assert(tick(4) && gSc.phy.allowed && regs[0][0x31]==2 && regs[0][0x32]==0x20 && regs[0][0x3a]==0x60);
    assert(tick(2) && !gSc.pumps);
    adc(0,0x15,busRaw); adc(1,0x15,busRaw);
    regs[0][0x0f]=regs[1][0x0f]=0x40;
    regs[0][9]=regs[1][9]=0;
    assert(tick(2) && gSc.pumps && !gSc.slavePumps && regs[0][7]==0x80 && regs[1][7]==1);
    assert(gSc.reg07[0]==0x80 && !regs[0][0x0f] && regs[1][0x0f]==0x40);
    for (int n=0;n<20;n++) assert(tick(3));
    assert(gSc.phy.code==61 && padVoocAdapter67(gSc.phy.model));
}
void masterOnlyVbat() {
    prepare();
    adc(0,0x1b,3310); adc(1,0x1b,5); // Only the master has remote VBATSNS.
    adc(0,0x15,1319); adc(1,0x15,1323);
    adc(0,0x13,10); adc(1,0x13,10);
    assert(beginLocked() && gSc.armStep==12 && routed);
    assert(gSc.input.leg[0].vbat==4138 && gSc.input.leg[1].vbat==7);
    startMaster(2247); // 8426 mV
    adc(0,0x13,800); // 1500 mA
    adc(1,0x15,2193); now+=40; // 8223 mV, below the 8226 mV start threshold
    assert(tick(3) && gSc.input.leg[0].ibus>1400 && !gSc.slavePumps);
    adc(1,0x15,2194); now+=40;
    assert(tick(3) && gSc.slavePumps && regs[1][7]==0x81);
    regs[0][6]=regs[1][6]=4;
    adc(0,0x13,1600); adc(1,0x13,1600); adc(1,0x15,2247);
    for (int n=0;n<2;n++) {
        now=gSc.feedAt;
        assert(tick(3) && gSc.session && gSc.pumps && gSc.slavePumps && !gSc.slaveSettleUntil);
        assert(gSc.phy.phase==PadVoocRun && gSc.phy.code==61 && gSc.fault==PadVoocOk);
    }
    adc(1,0x15,2180); now+=40; // 8175 mV, just below the 8176 mV running threshold
    assert(!tick(3) && gSc.fault==PadVoocProtection && !gSc.pumps && !gSc.slavePumps);
}
void txFailAndWaitBuck() {
    prepare();
    assert(beginLocked() && gSc.armStep==12 && routed);
    assert(tick(4) && tick(12));
    for (unsigned j=0;j<5;j++) {
        regs[0][0x2e]=0x80 | ((j==4 ? 2 : 0)<<1);
        regs[0][0x2f]=2;
        assert(serviceLocked());
    }
    assert(gSc.phy.checked && tick(5));
    // 67W 新型号 0x6c 带高位 0x80 发送：ModelHi = 0x0e -> model = 0xe0
    assert(tick(0x0e) && gSc.phy.model==0xe0);
    // 单独的 TXDATA_WR_FAIL_FLAG (0x08，无 RX_DONE) 不中断握手
    regs[0][0x2e]=0x00; regs[0][0x2f]=0x08;
    assert(serviceLocked() && gSc.session && gSc.fault==PadVoocOk && gSc.phy.model==0xe0);
    // 伴随 0x08 的第 10 帧 ModelLo = 0x0c 照常解帧识别 0x6c
    regs[0][0x2e]=0x80 | (0x0c<<1); regs[0][0x2f]=0x0a;
    assert(serviceLocked() && gSc.phy.model==0x6c && padVoocAdapter67(gSc.phy.model));
    assert(padVoocAdapterVerified(&gSc.phy) && !padVoocIdentified(&gSc.phy));
    assert(tick(13));
    for (int j=0;j<6;j++) assert(tick(1));
    assert(padVoocIdentified(&gSc.phy));
    // 等待主充挂起期间回复 bits=6 后，充电头间隔约 1 s 再问 cmd=4，不误触发 650 ms 超时
    assert(tick(4) && !gSc.phy.allowed && !gSc.pumps);
    now+=950; gSc.gaugeUntil=now+900;
    assert(tick(0) && gSc.session && gSc.fault==PadVoocOk);
    gSc.input.buckReady=true;
    assert(tick(4) && gSc.phy.allowed && regs[0][0x3a]==0x60);
    adc(0,0x15,2174); adc(1,0x15,2174);
    regs[0][0x0f]=regs[1][0x0f]=0x40;
    regs[0][9]=regs[1][9]=0;
    assert(tick(2) && gSc.pumps && regs[0][7]==0x80 && gSc.adcAt==now+40);
    // 模拟开泵初期 CHG_EN 瞬态自清零：在健康压差窗口内自动重写 0x80 自愈，不中断直充；首帧 cmd==3 后切换为 15ms 加速切入从泵
    regs[0][7]=0x00; now+=40;
    assert(tick(3) && gSc.session && gSc.pumps && gSc.restarts==1 && regs[0][7]==0x80 && gSc.phy.code==61 && gSc.adcAt==now+15);
    for (int n=0;n<20;n++) assert(tick(3));
    assert(gSc.phy.code==61);
    // PadVoocFrame 支持重试，且重试时执行 120 ms D+ 下拉复位窗口
    regs[0][0x2e]=0x86; regs[0][0x2f]=0x42;
    assert(!serviceLocked());
    giveBackLocked();
    assert(gSc.fault==PadVoocFrame && opd2404_svooc_retry() && gSc.retried);
    adc(0,0x15,1334); adc(1,0x15,1334);
    regs[0][0x0f]=regs[1][0x0f]=0;
    now=0; gSc.gaugeUntil=900;
    assert(beginLocked() && now==145 && !gSc.retried && gSc.armStep==12);
    giveBackLocked();
}
int main() {
    PadPumpAdc sample{};
    adc(0,0x15,1023);
    tears=1;
    assert(sampleLeg(0,sample) && sample.vbus==3840 && busReads==2);
    tears=3; busReads=0;
    assert(!sampleLeg(0,sample) && !tears && busReads==3);
    adc(0,0x15,0xf400); adc(0,0x1f,0xfe3c);
    assert(sampleLeg(0,sample) && sample.vbus==3840 && sample.dieDeciC==300);
    adc(0,0x1f,0xff01);
    assert(sampleLeg(0,sample) && sample.dieDeciC==1285);
    failPair=0x1f; assert(sampleLeg(0,sample) && sample.dieDeciC==0);
    failPair=0x13; assert(!sampleLeg(0,sample));
    failPair=0x15; assert(!sampleLeg(0,sample));
    failPair=0x1b; assert(!sampleLeg(0,sample));
    failPair=0;
    adc(0,0x19,3280);
    assert(sampleLeg(0,sample) && sample.vsys==4100);
    failPair=0x19; assert(sampleLeg(0,sample) && sample.vsys==0); failPair=0;
    prepare(); stuckSwitch=7;
    assert(!beginLocked() && gSc.armStep==3 && gSc.fault==PadVoocArm);
    stuckSwitch=0; giveBackLocked();
    assert(opd2404_svooc_retry() && !gSc.giveBack && !opd2404_svooc_retry());
    prepare(); stuckSwitch=0x2b;
    assert(!beginLocked() && gSc.armStep==10 && gSc.fault==PadVoocArm);
    stuckSwitch=0; giveBackLocked();
    prepare(); adc(1,0x15,2400); dischargeAt=75;
    assert(beginLocked() && now==75 && busReads==6 && gSc.armStep==12);
    giveBackLocked();
    prepare(); adc(0,0x15,1493); // 5598 mV after the last resample
    assert(beginLocked() && now==175 && busReads==14);
    giveBackLocked();
    prepare(); adc(1,0x15,1494); // 5602 mV
    assert(!beginLocked() && now==175 && !routed && gSc.armStep==7 && gSc.fault==PadVoocProtection);
    giveBackLocked();
    assert(!opd2404_svooc_retry() && gSc.giveBack);
    masterOnlyVbat();
    txFailAndWaitBuck();
    for (unsigned i=0;i<19;i++) {
        prepare();
        assert(beginLocked() && !gSc.pumps && asserted && held && routed);
        assert(now==25 && busReads==2 && !gSc.slavePumps && regs[1][0x3c]==0x40);
        assert(gSc.armStep==12 && gSc.reg04[0]==0x50 && gSc.reg04[1]==0x50 && gSc.reg2b[0]==0x81);
        assert((regs[0][0x3a]&0x40)==0x40 && !regs[0][0x34]);
        assert(!gSc.lastR0f[0] && !gSc.lastR0f[1] && !liveReads);
        for (const auto &r : regs)
            assert(r[1]==0xbf && r[4]==0x50 && r[5]==0xab && r[8]==0x0c && r[0x0d]==0x78 &&
                   r[0x0e]==0xd8 && !r[0x0f] && r[0x10]==0x02 && r[0x11]==0x80 &&
                   r[0x3a]==0x60 && r[0x3b]==0x04);
        if (i == 11) {
            adc(0,0x15,2400); adc(1,0x15,2400); now+=25;
            assert(!tick(4) && gSc.fault==PadVoocProtection && !gSc.pumps);
            continue;
        }
        startMaster(2174);
        regs[0][9]=0x03; // only the watchdog setting matters while running
        adc(0,0x13,320); now+=40;
        assert(tick(3) && !gSc.ucpArmed[0] && !gSc.slavePumps);
        adc(0,0x13,321); now+=40;
        assert(tick(3) && gSc.ucpArmed[0] && regs[0][5]==0x2b && regs[0][8]==0xec && !gSc.slavePumps);
        assert(regs[1][0x0f]==0x40);
        adc(1,0x15,2120); // 7950 mV = 2 * VBAT - 50 mV
        adc(0,0x13,800); now+=40;
        assert(tick(3) && gSc.slavePumps && regs[1][7]==0x81 && !gSc.ucpArmed[1]);
        assert(gSc.reg07[1]==0x81 && !regs[1][0x0f] && gSc.slaveSettleUntil==now+250);
        adc(1,0x15,2174);
        adc(0,0x13,1600); adc(1,0x13,1600); now+=85;
        regs[1][0x06]=4;
        if (i == 10) {
            assert(!tick(3) && gSc.fault==PadVoocProtection && !gSc.pumps);
            continue;
        }
        regs[0][0x06]=4;
        if (i==17 || i==18) {
            const auto deadline=gSc.slaveSettleUntil;
            if (i==17) regs[1][0x06]=0;
            else adc(1,0x13,400);
            assert(now<deadline && tick(3) && gSc.slavePumps && gSc.slaveSettleUntil==deadline);
            now=gSc.feedAt;
            assert(now>=deadline);
            if (i==18) {
                assert(!tick(3) && gSc.fault==PadVoocProtection && !gSc.slaveSettleUntil);
                continue;
            }
            regs[1][0x06]=4;
        }
        assert(tick(3) && gSc.activePowerMw>48000 && gSc.feedAt>now && !gSc.slaveSettleUntil);
        assert(gSc.pumps && gSc.slavePumps && gSc.phy.code==61 && !liveReads);
        assert(regs[0][9]==kScWatchdog && regs[1][9]==kScWatchdog);
        assert(gSc.ucpArmed[1] && regs[1][5]==0x2b && regs[1][8]==0xec);
        assert(tick(1) && gSc.phy.predata==padVoocWire(padVoocBits(19),false));
        now+=45;
        switch (i) {
            case 0: adc(1,0x1f,170); assert(tick(3) && gSc.phy.code==30);
                    now+=41; adc(1,0x1f,190); break;
            case 1: adc(0,0x13,2401); adc(1,0x13,0); break;
            case 2: data=true; break;
            case 3: ++generation; break;
            case 4: now+=651; break;
            case 5: gSc.input.soc=80; break;
            case 6: regs[1][9]=0; break;
            case 7: failedLeg=0; break;
            case 8: regs[0][0x0f]=0x40; break;
            case 9: adc(1,0x1f,170); assert(tick(0)); now+=451; break;
            case 12:
                gSc.input.tempDeciC=455;
                adc(0,0x13,805); adc(1,0x13,805); // 1510 + 1510 = 3020 mA，在 3.0A + 400mA 稳流容差内不误杀
                assert(tick(3) && gSc.phy.code==30);
                for (int n=0;n<3;n++) { now+=200; gSc.gaugeUntil=now+900; assert(tick(3) && !gSc.derateUntil); }
                adc(0,0x13,1600); adc(1,0x13,1600); now+=45; gSc.gaugeUntil=now+900;
                assert(tick(3) && gSc.derateUntil);
                now+=451; break;
            case 13:
                adc(0,0x13,250); adc(1,0x13,250);
                for (int n=1;n<=3;n++) {
                    assert(tick(0) && gSc.slavePumps && gSc.slaveLowStreak==n);
                    assert(tick(1) && gSc.slaveLowStreak==n);
                    now+=40;
                }
                assert(tick(0) && gSc.pumps && !gSc.slavePumps && !gSc.ucpArmed[1] && regs[1][7]==1);
                assert(gSc.reg07[1]==1 && !gSc.slaveSettleUntil);
                adc(0,0x13,800); adc(1,0x13,0); now+=40;
                assert(tick(0) && gSc.slavePumps && !gSc.ucpArmed[1]);
                assert(gSc.slaveSettleUntil==now+250 && regs[1][8]==0x0c);
                data=true; break;
            case 14: regs[1][6]=0; now+=160; break;
            case 15: adc(1,0x13,400); now+=160; break;
            case 16: adc(1,0x15,2090); adc(0,0x15,2107); break;
            case 17: regs[1][0x0f]=0x08; break;
        }
        assert(!tick(0) && !gSc.pumps && !gSc.session && !routed && !asserted && !held);
        assert(!(regs[1][7]&128) && gSc.giveBack);
        assert(!gSc.slavePumps && !gSc.ucpArmed[0] && !gSc.ucpArmed[1] && !gSc.slaveLowStreak);
        assert(!gSc.slaveSettleUntil);
        if (i==4) assert(gSc.fault==PadVoocTimeout && opd2404_svooc_retry() && !gSc.giveBack);
        if (i==8) assert(gSc.lastR0f[0]==0x40 && gSc.fault==PadVoocProtection);
        if (i==17) assert(gSc.lastR0f[1]==0x08 && gSc.fault==PadVoocProtection);
        if (i==7) assert(gSc.stopFailed && regs[0][9]==0x13);
        else assert(!(regs[0][7]&128) && !gSc.stopFailed);
    }
}
"""


class PowerSleepTest(unittest.TestCase):
    def compile_run(self, compiler, standard, suffix, source=HOST):
        if not shutil.which(compiler):
            self.skipTest(f"missing {compiler}")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / ("host" + suffix)
            exe = Path(tmp) / "host.exe"
            src.write_text(source, encoding="utf-8")
            subprocess.run([compiler, "-std=" + standard, "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "package"), str(src), "-o", str(exe)],
                           check=True, cwd=tmp)
            subprocess.run([str(exe)], check=True, cwd=tmp, timeout=10)

    def test_headers_c11(self):
        self.compile_run(os.environ.get("CC", "cc"), "c11", ".c")

    def test_headers_cpp17(self):
        self.compile_run(os.environ.get("CXX", "c++"), "c++17", ".cpp")

    def test_wcd_route_and_rollback(self):
        driver = (ROOT / "package/PadDp.cpp").read_text(encoding="utf-8")
        route = driver[driver.index("static bool wcdRouteDpdm("):driver.index("bool opd2404_wcd_usbss_set_audio(")]
        self.compile_run(os.environ.get("CXX", "c++"), "c++17", ".cpp", WCD.replace("@ROUTE@", route))

    def test_dual_pump_worker(self):
        driver = (ROOT / "package/PadSc8547.cpp").read_text(encoding="utf-8")
        state = driver[driver.index("bool workerStarted"):driver.index("bool present[2]")]
        state = state.replace("IOPMDriverAssertionID", "unsigned")
        control = driver[driver.index("bool portClear()"):driver.index("void phyWorker(")]
        control += driver[driver.index('extern "C" bool opd2404_svooc_retry('):
                          driver.index('extern "C" bool opd2404_svooc_available(')]
        code = PHY.replace("@STATE@", state).replace("@DRIVER@", control)
        self.compile_run(os.environ.get("CXX", "c++"), "c++17", ".cpp", code)

    def test_glink_handoff(self):
        driver = (ROOT / "package/PadPmicGlink.cpp").read_text(encoding="utf-8")
        control = driver[driver.index("void resetFastChargeSession("):driver.index("void otgAck(")]
        fields = driver[driver.index("bool pumpIcl,"):driver.index("pumpErrors, pumpGeneration;")
                        + len("pumpErrors, pumpGeneration;")]
        code = GLINK.replace("@FIELDS@", fields).replace("@CONTROL@", control)
        # Strict linking (no dynamic_lookup): verify both present and absent optional hook paths.
        self.compile_run(os.environ.get("CXX", "c++"), "c++17", ".cpp", code)
        self.compile_run(os.environ.get("CXX", "c++"), "c++17", ".cpp",
                         "#define TEST_MISSING_OPTIONAL 1\n" + code)

    def test_sleep_patches(self):
        for rel in ("xnu/opd2404-platform-sleep.patch", "armcpu/opd2404-spi-ipi-routes.patch"):
            patch = ROOT / "patches" / rel
            with tempfile.TemporaryDirectory() as tmp:
                stats = subprocess.check_output(["git", "apply", "--numstat", str(patch)], cwd=tmp)
                self.assertRegex(stats, rb"\d+\s+\d+\s+\S+")
            added = "\n".join(line[1:] for line in patch.read_text(encoding="utf-8").splitlines()
                              if line.startswith("+") and not line.startswith("+++"))
            if rel.startswith("xnu"):
                self.assertRegex(added, r"arm64_platform_sleep_hook\s*!=\s*NULL")
                self.assertIn("opd2404_sleep_ready", added)
                self.assertIn("opd2404-no-sleep", added)
                self.assertRegex(added, r"uint32_t\s+platformSleep\s*=\s*0")
                self.assertIn("hasPlatformSleep && platformSleep != 0 && noSleep == 0", added)
                self.assertIn("cpu_reset_handler = (uintptr_t)start_cpu_paddr", added)
                self.assertRegex(added, r"gSleepDisabledFlag\s*=\s*0")
            else:
                self.assertIn("opd2404_sleep_can_wait", added)
                self.assertIn("should_wake", added)
        board = (ROOT / "board.toml").read_text(encoding="utf-8")
        self.assertRegex(board, re.compile(r"^\s*sleep-disabled\s*=\s*1\b", re.M))

    def test_storage_and_battery_contracts(self):
        ufs = (ROOT / "package/PadUfsSleepPark.inc").read_text(encoding="utf-8")
        self.assertNotRegex(ufs, r"hostWrite\s*\(\s*0x18\b")
        for token in ("padSleepUic (0x17)", "padSleepUic (0x18)", "gPadMcq.coherentRings = false",
                      "opd2404_ufs_coherent_enable, 0", "padMcqSleepIdle"):
            self.assertIn(token, ufs)
        battery = (ROOT / "package/PadBattery.cpp").read_text(encoding="utf-8")
        for key in ("PumpVbusMV", "PumpIbusMA", "AdapterRatedWatts", "PowerTelemetryData",
                    "SystemVoltageIn", "SystemCurrentIn", "SystemPowerIn", "BatteryPower"):
            self.assertIn(f'"{key}"', battery)


if __name__ == "__main__":
    unittest.main()
